#!/usr/bin/env python3
"""Standalone R1 HTTP corpus replay for RealityEngine_CPP (RealityEngine_CPP#247).

Resolves the current regression corpus by the shared 4-step contract
(RealityEngine_CI/config/STANDALONE_CORPUS_CONTRACT.md, owner decision 2026-12-09):
  1. Explicit RE_CORPUS_MANIFEST / RE_MACHINES_DIR
  2. Sibling checkouts (reporting commit/branch/behind if off origin/main)
  3. Runtime sparse shallow fetch from upstream default branches into a temp dir
  4. Hard failure (never a count-based subset or stored copy)
"""
from __future__ import annotations

import argparse
import hashlib
import http.client
import json
import math
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

DEFAULT_UPSTREAM_CI_REPO = "https://github.com/jateeter/RealityEngine_CI.git"
DEFAULT_UPSTREAM_MACHINES_REPO = "https://github.com/jateeter/RealityEngine_Machines.git"
MANIFEST_REL = "config/regression-corpus.txt"
SEED_DIMENSION = 7680
UNCLASSIFIED = "UNCLASSIFIED"


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def git_out(repo_dir: Path, *args: str) -> str | None:
    proc = subprocess.run(
        ["git", "-C", str(repo_dir), *args],
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0:
        return None
    return proc.stdout.strip()


def inspect_sibling(name: str, repo_dir: Path) -> tuple[str, str | None]:
    commit = git_out(repo_dir, "rev-parse", "--short=12", "HEAD")
    if not commit:
        return "unknown", f"sibling {name} ({repo_dir}): not a git checkout"
    branch = git_out(repo_dir, "rev-parse", "--abbrev-ref", "HEAD") or "detached"
    counts = git_out(repo_dir, "rev-list", "--left-right", "--count", "origin/main...HEAD")
    if not counts:
        return commit, f"sibling {name} at {commit} (branch {branch}): origin/main ref unavailable"
    parts = counts.split()
    behind = int(parts[0]) if len(parts) == 2 else 0
    ahead = int(parts[1]) if len(parts) == 2 else 0
    if branch != "main" or behind != 0 or ahead != 0:
        return (
            commit,
            f"sibling {name} is not at origin/main: commit={commit} branch={branch} behind={behind} ahead={ahead}",
        )
    return commit, None


def sparse_fetch_upstream(repo_url: str, sparse_paths: list[str]) -> tuple[Path, str]:
    tmp_dir = Path(tempfile.mkdtemp(prefix="re-cpp-corpus-"))
    clone_cmd = [
        "git",
        "clone",
        "--quiet",
        "--depth",
        "1",
        "--filter=blob:none",
        "--sparse",
        "--branch",
        "main",
        repo_url,
        str(tmp_dir),
    ]
    res = subprocess.run(clone_cmd, capture_output=True, text=True)
    if res.returncode != 0:
        shutil.rmtree(tmp_dir, ignore_errors=True)
        tmp_dir = Path(tempfile.mkdtemp(prefix="re-cpp-corpus-"))
        fallback_cmd = [
            "git",
            "clone",
            "--quiet",
            "--depth",
            "1",
            "--sparse",
            "--branch",
            "main",
            repo_url,
            str(tmp_dir),
        ]
        res2 = subprocess.run(fallback_cmd, capture_output=True, text=True)
        if res2.returncode != 0:
            shutil.rmtree(tmp_dir, ignore_errors=True)
            raise RuntimeError(f"git clone {repo_url} failed: {res2.stderr.strip()}")
    sp = subprocess.run(
        ["git", "-C", str(tmp_dir), "sparse-checkout", "set", "--no-cone", *sparse_paths],
        capture_output=True,
        text=True,
    )
    if sp.returncode != 0:
        shutil.rmtree(tmp_dir, ignore_errors=True)
        raise RuntimeError(f"git sparse-checkout {repo_url} failed: {sp.stderr.strip()}")
    commit = git_out(tmp_dir, "rev-parse", "--short=12", "HEAD")
    if not commit:
        shutil.rmtree(tmp_dir, ignore_errors=True)
        raise RuntimeError(f"read HEAD commit of {repo_url}")
    return tmp_dir, commit


def default_workspace_root(repo_root: Path) -> Path:
    env_ws = os.environ.get("RE_WORKSPACE_ROOT", "").strip()
    if env_ws:
        return Path(env_ws)
    parent = repo_root.parent
    if (parent / "RealityEngine_Machines").is_dir():
        return parent
    ancestors = list(repo_root.parents)
    if len(ancestors) >= 4 and (ancestors[3] / "RealityEngine_Machines").is_dir():
        return ancestors[3]
    return parent


class ResolvedCorpus:
    def __init__(
        self,
        manifest_path: Path,
        manifest_source: str,
        manifest_sha256: str,
        corpus_dir: Path,
        corpus_source: str,
        files: list[str],
        excluded: list[str],
        warnings: list[str],
        cleanup_dirs: list[Path],
    ) -> None:
        self.manifest_path = manifest_path
        self.manifest_source = manifest_source
        self.manifest_sha256 = manifest_sha256
        self.corpus_dir = corpus_dir
        self.corpus_source = corpus_source
        self.files = files
        self.excluded = excluded
        self.warnings = warnings
        self._cleanup_dirs = cleanup_dirs

    def summary_line(self) -> str:
        return (
            f"corpus-replay: manifest={self.manifest_source} sha256={self.manifest_sha256} "
            f"corpus={self.corpus_source} files={len(self.files)} excluded={len(self.excluded)}"
        )

    def cleanup(self) -> None:
        for d in self._cleanup_dirs:
            shutil.rmtree(d, ignore_errors=True)


def resolve_regression_corpus(
    workspace_root: Path,
    env_manifest: str | None = None,
    env_machines_dir: str | None = None,
    upstream_ci_repo: str | None = None,
    upstream_machines_repo: str | None = None,
    disable_upstream: bool = False,
) -> ResolvedCorpus:
    ci_url = upstream_ci_repo or os.environ.get("RE_UPSTREAM_CI_REPO", "").strip() or DEFAULT_UPSTREAM_CI_REPO
    m_url = upstream_machines_repo or os.environ.get("RE_UPSTREAM_MACHINES_REPO", "").strip() or DEFAULT_UPSTREAM_MACHINES_REPO
    warnings: list[str] = []
    cleanup_dirs: list[Path] = []
    try:
        # Steps 1-4 for manifest
        if env_manifest:
            mp = Path(env_manifest)
            if not mp.is_file():
                raise RuntimeError(f"RE_CORPUS_MANIFEST unreadable: {env_manifest}")
            manifest_path, manifest_source = mp, f"env:{env_manifest}"
        else:
            sib_ci = workspace_root / "RealityEngine_CI"
            sib_manifest = sib_ci / MANIFEST_REL
            if sib_manifest.is_file():
                commit, warn = inspect_sibling("RealityEngine_CI", sib_ci)
                if warn:
                    warnings.append(warn)
                manifest_path, manifest_source = sib_manifest, f"sibling:{commit}"
            elif disable_upstream:
                raise RuntimeError(f"UNAVAILABLE: manifest not found at {sib_manifest} and upstream fetch disabled")
            else:
                tmp_ci, commit = sparse_fetch_upstream(ci_url, [f"/{MANIFEST_REL}"])
                cleanup_dirs.append(tmp_ci)
                manifest_path, manifest_source = tmp_ci / MANIFEST_REL, f"upstream:{commit}"

        raw_manifest = manifest_path.read_bytes()
        manifest_sha = sha256_hex(raw_manifest)
        entries = [
            line.strip()
            for line in raw_manifest.decode("utf-8").splitlines()
            if line.strip() and not line.lstrip().startswith("#")
        ]
        if not entries:
            raise RuntimeError(f"manifest {manifest_path} declared 0 entries")

        # Steps 1-4 for corpus directory
        if env_machines_dir:
            md = Path(env_machines_dir)
            if not md.is_dir():
                raise RuntimeError(f"RE_MACHINES_DIR unreadable: {env_machines_dir}")
            corpus_dir, corpus_source = md, f"env:{env_machines_dir}"
        else:
            sib_m = workspace_root / "RealityEngine_Machines"
            sib_machines = sib_m / "machines"
            if sib_machines.is_dir():
                commit, warn = inspect_sibling("RealityEngine_Machines", sib_m)
                if warn:
                    warnings.append(warn)
                corpus_dir, corpus_source = sib_machines, f"sibling:{commit}"
            elif disable_upstream:
                raise RuntimeError(f"UNAVAILABLE: corpus not found at {sib_machines} and upstream fetch disabled")
            else:
                sparse_paths = ["/semantics-manifest.json", *[f"/machines/{e}" for e in entries]]
                tmp_m, commit = sparse_fetch_upstream(m_url, sparse_paths)
                cleanup_dirs.append(tmp_m)
                corpus_dir, corpus_source = tmp_m / "machines", f"upstream:{commit}"

        files: list[str] = []
        excluded: list[str] = []
        for entry in entries:
            if (corpus_dir / entry).is_file():
                files.append(entry)
            elif entry.startswith("domains/"):
                raise RuntimeError(f"manifest entry {entry!r} missing from corpus {corpus_dir}")
            else:
                excluded.append(entry)
        if not files:
            raise RuntimeError(f"manifest {manifest_path} matched 0 files in {corpus_dir} (refusing count-based fallback)")

        return ResolvedCorpus(
            manifest_path=manifest_path,
            manifest_source=manifest_source,
            manifest_sha256=manifest_sha,
            corpus_dir=corpus_dir,
            corpus_source=corpus_source,
            files=files,
            excluded=excluded,
            warnings=warnings,
            cleanup_dirs=cleanup_dirs,
        )
    except Exception:
        for d in cleanup_dirs:
            shutil.rmtree(d, ignore_errors=True)
        raise


def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def http_json(port: int, method: str, path: str, body: Any = None) -> tuple[int, Any]:
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
    try:
        headers = {"Content-Type": "application/json"} if body is not None else {}
        payload = json.dumps(body).encode("utf-8") if body is not None else None
        conn.request(method, path, body=payload, headers=headers)
        resp = conn.getresponse()
        raw = resp.read().decode("utf-8", errors="replace")
        try:
            parsed = json.loads(raw) if raw.strip() else None
        except json.JSONDecodeError:
            parsed = raw
        return resp.status, parsed
    finally:
        conn.close()


def parse_vector(raw: Any) -> list[float] | None:
    if isinstance(raw, str):
        try:
            raw = json.loads(raw)
        except json.JSONDecodeError:
            return None
    if not isinstance(raw, list):
        return None
    out: list[float] = []
    for item in raw:
        if isinstance(item, bool) or not isinstance(item, (int, float)):
            return None
        out.append(float(item))
    return out


def same_vec(a: list[float], b: list[float]) -> bool:
    return len(a) == len(b) and all(math.fabs(x - y) < 1e-9 for x, y in zip(a, b))


def run_self_test() -> int:
    def git_ok(d: Path, *args: str) -> str:
        env = dict(
            os.environ,
            GIT_AUTHOR_NAME="Test",
            GIT_AUTHOR_EMAIL="test@example.com",
            GIT_COMMITTER_NAME="Test",
            GIT_COMMITTER_EMAIL="test@example.com",
        )
        p = subprocess.run(["git", "-C", str(d), *args], env=env, capture_output=True, text=True)
        assert p.returncode == 0, (args, p.stderr)
        return p.stdout.strip()

    with tempfile.TemporaryDirectory(prefix="re-cpp-r1-selftest-") as tmp:
        root = Path(tmp)
        ci_up, m_up, empty_ws = root / "ci", root / "machines", root / "empty"
        (ci_up / "config").mkdir(parents=True)
        (m_up / "machines" / "domains" / "a").mkdir(parents=True)
        (m_up / "machines" / "domains" / "b").mkdir(parents=True)
        empty_ws.mkdir()

        git_ok(ci_up, "init", "-b", "main")
        (ci_up / MANIFEST_REL).write_text("domains/a/M1.json\nrag_corrective_cycle.json\n")
        git_ok(ci_up, "add", ".")
        git_ok(ci_up, "commit", "-m", "init")
        ci_sha = git_ok(ci_up, "rev-parse", "--short=12", "HEAD")

        git_ok(m_up, "init", "-b", "main")
        (m_up / "machines" / "domains" / "a" / "M1.json").write_text("{}")
        (m_up / "machines" / "domains" / "b" / "M2.json").write_text("{}")
        (m_up / "semantics-manifest.json").write_text("{}")
        git_ok(m_up, "add", ".")
        git_ok(m_up, "commit", "-m", "init")
        m_sha = git_ok(m_up, "rev-parse", "--short=12", "HEAD")

        res = resolve_regression_corpus(empty_ws, upstream_ci_repo=str(ci_up), upstream_machines_repo=str(m_up))
        try:
            assert res.manifest_source == f"upstream:{ci_sha}", res.manifest_source
            assert res.corpus_source == f"upstream:{m_sha}", res.corpus_source
            assert res.files == ["domains/a/M1.json"], res.files
            assert res.excluded == ["rag_corrective_cycle.json"], res.excluded
        finally:
            res.cleanup()

        # Upstream manifest update changes next run without repo edits
        (ci_up / MANIFEST_REL).write_text("domains/a/M1.json\ndomains/b/M2.json\n")
        git_ok(ci_up, "add", ".")
        git_ok(ci_up, "commit", "-m", "add M2")
        res2 = resolve_regression_corpus(empty_ws, upstream_ci_repo=str(ci_up), upstream_machines_repo=str(m_up))
        try:
            assert res2.files == ["domains/a/M1.json", "domains/b/M2.json"], res2.files
        finally:
            res2.cleanup()

        # Step 4 refuses count-based fallback
        failed = False
        try:
            resolve_regression_corpus(empty_ws, disable_upstream=True)
        except RuntimeError:
            failed = True
        assert failed, "Step 4 must fail when unresolved"

        # Step 1 explicit env wins
        res_env = resolve_regression_corpus(
            empty_ws,
            env_manifest=str(ci_up / MANIFEST_REL),
            env_machines_dir=str(m_up / "machines"),
            disable_upstream=True,
        )
        try:
            assert res_env.manifest_source.startswith("env:")
            assert res_env.corpus_source.startswith("env:")
        finally:
            res_env.cleanup()

    print("PASS: C++ R1 corpus resolution contract self-test")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--server-bin", default=None)
    args = parser.parse_args()
    if args.self_test:
        return run_self_test()

    repo_root = Path(__file__).resolve().parent.parent
    server_bin = Path(args.server_bin) if args.server_bin else repo_root / "bin" / "reality_engine_server"
    if not server_bin.is_file():
        print(f"ERROR: server binary missing at {server_bin} (run `make all` first)", file=sys.stderr)
        return 1

    resolved = resolve_regression_corpus(
        default_workspace_root(repo_root),
        env_manifest=os.environ.get("RE_CORPUS_MANIFEST", "").strip() or None,
        env_machines_dir=os.environ.get("RE_MACHINES_DIR", "").strip() or None,
        disable_upstream=os.environ.get("RE_CORPUS_NO_UPSTREAM") == "1",
    )
    try:
        for w in resolved.warnings:
            print(f"WARNING: {w}", file=sys.stderr)
        print(resolved.summary_line(), flush=True)

        port = free_port()
        results: dict[str, tuple[str, str]] = {}  # check_id -> (verdict, detail)

        def record_once(check_id: str, ok: bool, detail: str) -> None:
            cur = results.get(check_id)
            if cur and cur[0] == "fail":
                return
            if ok:
                results.setdefault(check_id, ("pass", detail))
            else:
                results[check_id] = ("fail", detail)

        with tempfile.TemporaryDirectory(prefix="re-cpp-r1-run-") as run_tmp:
            empty_dir = Path(run_tmp) / "empty-machines"
            clock_dir = Path(run_tmp) / "clocks"
            empty_dir.mkdir()
            clock_dir.mkdir()
            env = os.environ.copy()
            env["INSTANCE_CLOCK_DIR"] = str(clock_dir)
            env["INSTANCE_ID"] = "cpp-r1"
            env["INSTANCE_UUID"] = ""
            env["ARBITRATION_REGISTRY"] = "/nonexistent"
            env["RE_SNAPSHOT_STORE"] = "off"
            for k in ("RE_TLS_CERT", "RE_TLS_KEY", "RE_TLS_CA", "RE_TLS_CRL"):
                env.pop(k, None)

            proc = subprocess.Popen(
                [str(server_bin), str(port), str(empty_dir), str(SEED_DIMENSION)],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            try:
                for _ in range(100):
                    if proc.poll() is not None:
                        out = proc.stdout.read() if proc.stdout else ""
                        raise RuntimeError(f"C++ RE exited early ({proc.returncode}): {out}")
                    try:
                        code, _ = http_json(port, "GET", "/api/health")
                        if code == 200:
                            break
                    except Exception:
                        time.sleep(0.1)
                else:
                    raise RuntimeError(f"C++ RE did not become healthy on :{port}")

                for rel_file in resolved.files:
                    definition = json.loads((resolved.corpus_dir / rel_file).read_text(encoding="utf-8"))
                    machine = definition.get("machine") if isinstance(definition.get("machine"), dict) else definition
                    declared_events = sum(
                        len(seq.get("events", []))
                        for seq in (machine.get("sequences") or [])
                        if isinstance(seq, dict)
                    )
                    code, reg = http_json(port, "POST", "/api/machines", definition)
                    reg_machine = reg.get("machine", {}) if isinstance(reg, dict) else {}
                    reg_id = reg_machine.get("id", "")
                    total_events = reg_machine.get("totalEvents", 0)
                    if code != 200 or not reg_id:
                        results[f"load:{rel_file}"] = ("fail", f"POST /api/machines answered {code}")
                        continue
                    if total_events == declared_events and declared_events > 0:
                        results[f"load:{rel_file}"] = ("pass", f"{total_events} events")
                    else:
                        results[f"load:{rel_file}"] = (
                            "fail",
                            f"registered {total_events} events; file declares {declared_events}",
                        )

                    try:
                        _, cfg = http_json(port, "GET", "/api/config")
                        ev_dim = cfg.get("eventDimension") if isinstance(cfg, dict) else None
                        record_once(
                            "key:config.eventDimension",
                            isinstance(ev_dim, (int, float)) and ev_dim > 0,
                            "GET /api/config must report eventDimension",
                        )
                        dim = int(ev_dim or (cfg.get("dimension") if isinstance(cfg, dict) else 0) or 0)
                        pm = machine.get("perceptualMapping") or {}
                        offset = int((pm.get("input") or {}).get("offset", 0))
                        out_offset = (pm.get("output") or {}).get("offset")

                        input_seqs = definition.get("inputSequences")
                        if not isinstance(input_seqs, list):
                            input_seqs = machine.get("inputSequences")
                        if not isinstance(input_seqs, list):
                            continue

                        for idx, seq in enumerate(input_seqs):
                            check_id = f"seq:{rel_file}#{idx}"
                            if not isinstance(seq, dict):
                                continue
                            meta = seq.get("metadata") or {}
                            exp_count = meta.get("expectedOutputCount")
                            exp_vec = parse_vector(meta.get("expectedOutputVector"))
                            seq_name = seq.get("name", "unnamed")
                            if exp_count is None and exp_vec is None:
                                results[check_id] = ("not-compared", f"no declared oracle ({seq_name})")
                                continue

                            http_json(port, "POST", "/api/engine/reset")
                            emitted: list[list[float]] = []
                            problem: str | None = None
                            for ev in seq.get("events") or []:
                                vals = parse_vector(ev)
                                if vals is None:
                                    problem = "non-numeric event"
                                    break
                                if offset + len(vals) > dim:
                                    problem = f"input region ends past eventDimension {dim}"
                                    break
                                p_code, p_resp = http_json(
                                    port, "POST", f"/api/machines/{reg_id}/process", {"inputEvent": vals}
                                )
                                if p_code != 200 or not isinstance(p_resp, dict):
                                    problem = f"POST /api/machines/:id/process answered {p_code}"
                                    break
                                res_obj = p_resp.get("result") if isinstance(p_resp.get("result"), dict) else p_resp
                                record_once(
                                    "key:machine-process.inputEvent",
                                    "inputEvent" in res_obj,
                                    "transition must carry inputEvent",
                                )
                                if res_obj.get("machineOutput") is not None:
                                    emitted.append(parse_vector(res_obj.get("mergedOutput")) or [])

                            if problem:
                                results[check_id] = ("fail", f"{seq_name}: {problem}")
                                continue

                            wrong: list[str] = []
                            if exp_count is not None and len(emitted) != int(exp_count):
                                wrong.append(f"emitted {len(emitted)} outputs, declared {int(exp_count)}")
                            if exp_vec is not None:
                                matched_last = bool(emitted) and same_vec(emitted[-1], exp_vec)
                                if not matched_last:
                                    matched_space = False
                                    if out_offset is not None:
                                        st_code, st_body = http_json(port, "GET", "/api/perceptual-simulation/state")
                                        if st_code == 200 and isinstance(st_body, dict):
                                            state_obj = st_body.get("state") if isinstance(st_body.get("state"), dict) else st_body
                                            space = parse_vector(state_obj.get("perceptualSpace"))
                                            out_i = int(out_offset)
                                            if space is not None and out_i + len(exp_vec) <= len(space):
                                                matched_space = same_vec(space[out_i : out_i + len(exp_vec)], exp_vec)
                                    if not matched_space:
                                        if emitted:
                                            wrong.append(f"last output {emitted[-1]}, declared {exp_vec}")
                                        else:
                                            wrong.append(f"no output, declared {exp_vec}")

                            if wrong:
                                results[check_id] = ("fail", f"{seq_name}: {'; '.join(wrong)}")
                            else:
                                results[check_id] = ("pass", seq_name)
                    finally:
                        http_json(port, "DELETE", f"/api/machines/{reg_id}")
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()

        known_path = repo_root / "conformance" / "known-failures.json"
        known: dict[str, Any] = {}
        if known_path.is_file():
            known = json.loads(known_path.read_text(encoding="utf-8")).get("entries", {})

        if os.environ.get("R1_RECORD_KNOWN") == "1":
            known_path.parent.mkdir(parents=True, exist_ok=True)
            entries_out = {
                cid: {
                    "issue": (known.get(cid) or {}).get("issue", UNCLASSIFIED),
                    "detail": detail,
                }
                for cid, (verdict, detail) in sorted(results.items())
                if verdict == "fail"
            }
            known_path.write_text(
                json.dumps(
                    {
                        "schema": 1,
                        "purpose": "R1 ratchet for C++ RE corpus conformance (RealityEngine_CPP#247).",
                        "entries": entries_out,
                    },
                    indent=2,
                )
                + "\n",
                encoding="utf-8",
            )

        passed = known_failing = not_compared = 0
        unexpected: list[str] = []
        stale: list[str] = []
        unclassified: list[str] = []
        for cid, (verdict, detail) in sorted(results.items()):
            listed = known.get(cid)
            if verdict == "not-compared":
                not_compared += 1
            elif verdict == "pass" and listed is None:
                passed += 1
            elif verdict == "pass" and listed is not None:
                stale.append(cid)
            elif verdict == "fail" and listed is not None:
                known_failing += 1
                iss = str(listed.get("issue", "")).strip()
                if not iss or iss == UNCLASSIFIED:
                    unclassified.append(cid)
            else:
                unexpected.append(f"{cid}: {detail}")

        orphaned = [cid for cid in sorted(known) if cid not in results]
        print(
            f"R1: {passed} pass, {known_failing} known failure, {not_compared} not compared, "
            f"{len(unexpected)} unexpected, {len(stale)} stale, {len(orphaned)} orphaned"
        )
        for u in unexpected:
            print(f"  UNEXPECTED {u}", file=sys.stderr)
        problems: list[str] = []
        if unexpected:
            problems.append(f"{len(unexpected)} unexpected failure(s)")
        if stale:
            problems.append(f"stale known-failures must be removed: {stale}")
        if orphaned:
            problems.append(f"orphaned known-failures not reached: {orphaned}")
        if unclassified:
            problems.append(f"{len(unclassified)} known-failures still {UNCLASSIFIED}")
        if problems:
            print("R1 FAILED: " + "; ".join(problems), file=sys.stderr)
            return 1
        return 0
    finally:
        resolved.cleanup()


if __name__ == "__main__":
    raise SystemExit(main())
