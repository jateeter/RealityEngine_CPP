#!/usr/bin/env bash

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

REALITY_ENGINE_E2E_PORT="${REALITY_ENGINE_E2E_PORT:-5401}"
PERCEPTION_ENGINE_E2E_PORT="${PERCEPTION_ENGINE_E2E_PORT:-5400}"
OPENAI_STUB_E2E_PORT="${OPENAI_STUB_E2E_PORT:-5412}"
# Second PE instance, booted with no source-bootstrap flag, used by the
# declaration checks at the end of this script (RealityEngine_CPP#40).
DECLARATION_PE_E2E_PORT="${DECLARATION_PE_E2E_PORT:-5413}"
VECTOR_DIMENSION="${VECTOR_DIMENSION:-7680}"
MACHINES_DIR="${MACHINES_DIR:-../RealityEngine_Machines/machines}"
LOCAL_AI_API_URL="${LOCAL_AI_API_URL:-http://localhost:4000}"
LOCAL_AI_MACHINES_DIR="${LOCAL_AI_MACHINES_DIR:-../localAIStack/data/machines}"

REALITY_PID=""
PERCEPTION_PID=""
DECLARATION_PE_PID=""
OPENAI_STUB_PID=""

cleanup() {
  if [ -n "$DECLARATION_PE_PID" ] && kill -0 "$DECLARATION_PE_PID" >/dev/null 2>&1; then
    kill "$DECLARATION_PE_PID" >/dev/null 2>&1 || true
    wait "$DECLARATION_PE_PID" >/dev/null 2>&1 || true
  fi
  if [ -n "$OPENAI_STUB_PID" ] && kill -0 "$OPENAI_STUB_PID" >/dev/null 2>&1; then
    kill "$OPENAI_STUB_PID" >/dev/null 2>&1 || true
    wait "$OPENAI_STUB_PID" >/dev/null 2>&1 || true
  fi
  if [ -n "$PERCEPTION_PID" ] && kill -0 "$PERCEPTION_PID" >/dev/null 2>&1; then
    kill "$PERCEPTION_PID" >/dev/null 2>&1 || true
    wait "$PERCEPTION_PID" >/dev/null 2>&1 || true
  fi
  if [ -n "$REALITY_PID" ] && kill -0 "$REALITY_PID" >/dev/null 2>&1; then
    kill "$REALITY_PID" >/dev/null 2>&1 || true
    wait "$REALITY_PID" >/dev/null 2>&1 || true
  fi
}
trap cleanup EXIT

wait_for_http() {
  local url="$1"
  local name="$2"
  local i
  for i in $(seq 1 40); do
    if curl -sf "$url" >/dev/null 2>&1; then
      return 0
    fi
    sleep 0.25
  done
  echo "$name did not become ready at $url" >&2
  return 1
}

assert_machine_count_gt_zero() {
  python3 -c '
import json, sys
data = json.load(sys.stdin)
count = len(data.get("machines", []))
if count <= 0:
    raise SystemExit(f"expected at least one loaded machine, got {count}")
'
}

assert_push_success() {
  local payload="$1"
  python3 -c '
import json, sys
data = json.loads(sys.argv[1])
if data.get("success") is not True:
    raise SystemExit(f"push did not report success: {data!r}")
if data.get("globalStep", 0) <= 0:
    raise SystemExit(f"push did not advance globalStep: {data!r}")
step = data.get("step")
if not isinstance(step, dict) or not step.get("mergeBatch"):
    raise SystemExit(f"push response did not include a non-empty mergeBatch: {data!r}")
' "$payload"
}

assert_result_count() {
  local payload="$1"
  local expected="$2"
  python3 -c '
import json, sys
data = json.loads(sys.argv[1])
expected = int(sys.argv[2])
count = len(data.get("results", []))
if count != expected:
    raise SystemExit(f"expected {expected} result(s), got {count}: {data!r}")
' "$payload" "$expected"
}

# Delete every PE source whose region overlaps [offset, offset+length).
# Asserts afterwards that none remains, so a failed delete cannot pass quietly.
clear_region_sources() {
  local pe_url="$1" offset="$2" length="$3" id
  for id in $(curl -sf "${pe_url}/api/sources" | python3 -c '
import json, sys
lo, n = int(sys.argv[1]), int(sys.argv[2])
data = json.load(sys.stdin)
data = data.get("sources", data) if isinstance(data, dict) else data
for s in data:
    r = s.get("region") or {}
    o, l = int(r.get("offset", -1)), int(r.get("length", 0))
    if o < lo + n and lo < o + l:
        print(s["id"])
' "$offset" "$length"); do
    curl -sf -X DELETE "${pe_url}/api/sources/${id}" >/dev/null
  done
  curl -sf "${pe_url}/api/sources" | python3 -c '
import json, sys
lo, n = int(sys.argv[1]), int(sys.argv[2])
data = json.load(sys.stdin)
data = data.get("sources", data) if isinstance(data, dict) else data
left = [s["id"] for s in data if int((s.get("region") or {}).get("offset", -1)) < lo + n and lo < int((s.get("region") or {}).get("offset", -1)) + int((s.get("region") or {}).get("length", 0))]
if left:
    sys.exit(f"sources still writing [{lo}:{lo+n}] after clear: {left}")
' "$offset" "$length"
}

# Shift a chain machine's regions from its authored [4600:4608] to start at $2.
relocate_chain() {
  printf '%s' "$1" | python3 -c '
import json, sys
base = int(sys.argv[1]); doc = json.load(sys.stdin)
pm = doc["machine"]["perceptualMapping"]
for k in ("input", "output"):
    pm[k]["offset"] = base + (pm[k]["offset"] - 4600)
print(json.dumps(doc, separators=(",", ":")))
' "$2"
}

assert_merge_region() {
  local payload="$1"
  local offset="$2"
  local length="$3"
  # The step response travels on stdin, not argv: with the full corpus resident
  # its mergeBatch exceeds ARG_MAX, and argv failed the run with "Argument list
  # too long" (exit 126) at the first chain assertion. That was masked while the
  # completion assertion before it failed (RealityEngine_CPP#144).
  printf '%s' "$payload" | python3 -c '
import json, sys
data = json.load(sys.stdin)
offset = int(sys.argv[1])
length = int(sys.argv[2])
step = data.get("step", {})
for merge in step.get("mergeBatch", []):
    region = merge.get("region", {})
    if region.get("offset") == offset and region.get("length") == length:
        break
else:
    raise SystemExit(f"expected merge region offset={offset} length={length}: {data!r}")
space = step.get("perceptualSpace", [])
if len(space) < offset + length or space[offset:offset + length] != [1, 0]:
    raise SystemExit(f"expected perceptualSpace[{offset}:{offset + length}] == [1, 0]: {space[offset:offset + length]!r}")
' "$offset" "$length"
}

expected_machine_test_source_count() {
  python3 -c '
import json, pathlib, sys
root = pathlib.Path(sys.argv[1])
count = 0
for path in root.rglob("*.json"):
    data = json.loads(path.read_text())
    machine = data.get("machine", {})
    mapping = machine.get("perceptualMapping", {})
    seqs = machine.get("inputSequences", [])
    if not isinstance(seqs, list) or not seqs:
        seqs = machine.get("sequences", [])
    if (
        isinstance(mapping, dict)
        and isinstance(mapping.get("input"), dict)
        and isinstance(seqs, list)
        and any(seq.get("events") for seq in seqs)
    ):
        count += 1
print(count)
' "$MACHINES_DIR"
}

assert_machine_test_sources() {
  local payload="$1"
  local expected="$2"
  printf "%s" "$payload" | python3 -c '
import json, sys
data = json.load(sys.stdin)
expected = int(sys.argv[1])
sources = data.get("sources", [])
test_sources = [s for s in sources if s.get("type") == "test"]
if len(test_sources) != expected:
    raise SystemExit(f"expected {expected} machine test sources, got {len(test_sources)}")
missing = []
for source in test_sources:
    if not source.get("inputs"):
        missing.append(f"{source.get('id')}:inputs")
    metadata = source.get("metadata")
    if not isinstance(metadata, dict):
        missing.append(f"{source.get('id')}:metadata")
    elif not isinstance(metadata.get("segments"), list) or not metadata.get("segments"):
        missing.append(f"{source.get('id')}:metadata.segments")
if missing:
    raise SystemExit("test sources missing full representation: " + ", ".join(missing[:20]))
' "$expected"
}

count_test_sources() {
  python3 -c '
import json, sys
data = json.load(sys.stdin)
print(len([s for s in data.get("sources", []) if s.get("type") == "test"]))
'
}

assert_test_source_count() {
  local payload="$1"
  local expected="$2"
  local context="$3"
  local actual
  actual="$(printf "%s" "$payload" | count_test_sources)"
  if [ "$actual" != "$expected" ]; then
    echo "${context}: expected ${expected} test source(s), got ${actual}" >&2
    exit 1
  fi
}

assert_source_active() {
  local payload="$1"
  local source_id="$2"
  local expected="$3"
  local context="$4"
  printf "%s" "$payload" | python3 -c '
import json, sys
data = json.load(sys.stdin)
wanted, expected, context = sys.argv[1], sys.argv[2] == "true", sys.argv[3]
for source in data.get("sources", []):
    if source.get("id") == wanted:
        actual = source.get("active")
        if actual is not expected:
            raise SystemExit(f"{context}: expected {wanted} active={expected}, got {actual!r}")
        break
else:
    raise SystemExit(f"{context}: {wanted} is not in the declared set")
' "$source_id" "$expected" "$context"
}

assert_source_inactive() {
  local payload="$1"
  local source_id="$2"
  printf "%s" "$payload" | python3 -c '
import json, sys
data = json.load(sys.stdin)
wanted = sys.argv[1]
for source in data.get("sources", []):
    if source.get("id") == wanted:
        if source.get("active") is not False:
            raise SystemExit(f"expected {wanted} to report active:false after reset: {source!r}")
        if not source.get("lastValue"):
            raise SystemExit(f"reset discarded lastValue on {wanted}: {source!r}")
        break
else:
    raise SystemExit(f"reset dropped source {wanted} from the declared set")
' "$source_id"
}

assert_completion_success() {
  local payload="$1"
  python3 -c '
import json, sys
data = json.loads(sys.argv[1])
if data.get("success") is not True:
    raise SystemExit(f"completion did not report success: {data!r}")
completion = data.get("completion", {})
if completion.get("provider") != "e2e" or completion.get("agent") != "e2e":
    raise SystemExit(f"unexpected completion metadata: {completion!r}")
if completion.get("sourceMappingId") != "agent-completion-risk":
    raise SystemExit(f"completion did not resolve configured source mapping: {completion!r}")
source = data.get("signal", {}).get("source", {})
if source.get("sensorId") != "agent.e2e.completion":
    raise SystemExit(f"completion did not commit to expected sensor source: {source!r}")
if source.get("lastValue") != [1, 0, 0.75, 0]:
    raise SystemExit(f"completion source lastValue mismatch: {source!r}")
' "$payload"
}

assert_healthkit_ingest_success() {
  local payload="$1"
  python3 -c '
import json, sys
data = json.loads(sys.argv[1])
if data.get("success") is not True:
    raise SystemExit(f"HealthKit ingest failed: {data!r}")
results = data.get("results", [])
if results:
    raise SystemExit(f"HealthKit returned legacy results shape: {data!r}")
resolved = data.get("resolved", [])
if len(resolved) != 1 or resolved[0].get("resolved") is not True:
    raise SystemExit(f"HealthKit result mismatch: {data!r}")
if resolved[0].get("sourceMappingId") != "healthkit-activity":
    raise SystemExit(f"HealthKit source mapping mismatch: {resolved[0]!r}")
if resolved[0].get("sensorId") != "healthkit.step-count":
    raise SystemExit(f"HealthKit sensor id mismatch: {resolved[0]!r}")
source = resolved[0].get("source", {})
if source.get("lastValue") != [1, 0, 0.9, 0]:
    raise SystemExit(f"HealthKit lastValue mismatch: {source!r}")
' "$payload"
}

assert_carekit_ingest_success() {
  python3 - "$1" <<'PY'
import json, sys
data = json.loads(sys.argv[1])
if not data.get("success"):
    raise SystemExit(f"CareKit ingest failed: {data!r}")
results = data.get("results", [])
if len(results) != 1:
    raise SystemExit(f"CareKit result mismatch: {data!r}")
if results[0].get("sourceMappingId") != "carekit-task":
    raise SystemExit(f"CareKit source mapping mismatch: {results[0]!r}")
if results[0].get("sensorId") != "carekit.task-adherence":
    raise SystemExit(f"CareKit sensor id mismatch: {results[0]!r}")
source = results[0].get("result", {}).get("source", {})
if source.get("lastValue") != [1, 0, 0.8, 0.95]:
    raise SystemExit(f"CareKit lastValue mismatch: {source!r}")
PY
}

assert_integration_registry_loaded() {
  local payload="$1"
  python3 -c '
import json, sys
data = json.loads(sys.argv[1])
if data.get("loaded") is not True:
    raise SystemExit(f"integration registry did not load: {data!r}")
ids = {m.get("id") for m in data.get("sourceMappings", [])}
if "agent-completion-risk" not in ids:
    raise SystemExit(f"expected agent-completion-risk source mapping: {data!r}")
' "$payload"
}

first_dispatch_record_id() {
  python3 -c '
import json, sys
data = json.load(sys.stdin)
records = data.get("records", [])
if not records:
    raise SystemExit(f"expected at least one dispatch record: {data!r}")
print(records[0]["id"])
'
}

assert_dispatch_update_success() {
  local payload="$1"
  python3 -c '
import json, sys
data = json.loads(sys.argv[1])
if data.get("success") is not True:
    raise SystemExit(f"dispatch update failed: {data!r}")
record = data.get("record", {})
if record.get("status") != "delivered":
    raise SystemExit(f"dispatch status was not updated: {record!r}")
if record.get("attempts") != 1:
    raise SystemExit(f"dispatch attempts was not incremented: {record!r}")
receipt = record.get("providerReceipt", {})
if receipt.get("adapter") != "e2e" or receipt.get("externalRunId") != "run-e2e":
    raise SystemExit(f"dispatch provider receipt mismatch: {receipt!r}")
' "$payload"
}

assert_openai_dispatch_success() {
  local payload="$1"
  python3 -c '
import json, sys
data = json.loads(sys.argv[1])
if data.get("success") is not True:
    raise SystemExit(f"OpenAI dispatch failed: {data!r}")
if data.get("provider") != "openai":
    raise SystemExit(f"unexpected provider: {data!r}")
receipt = data.get("receipt", {})
if receipt.get("status") != "sent" or receipt.get("adapter") != "openai":
    raise SystemExit(f"receipt mismatch: {receipt!r}")
fmt = data.get("response", {}).get("receivedTextFormat", {})
if fmt.get("type") != "json_schema" or fmt.get("strict") is not True:
    raise SystemExit(f"OpenAI payload was not schema-strict: {fmt!r}")
required = fmt.get("schema", {}).get("required", [])
if required != ["completed", "failed", "confidence", "actionClass"]:
    raise SystemExit(f"OpenAI schema required fields mismatch: {required!r}")
signal = data.get("completion", {}).get("signal", {}).get("source", {})
if signal.get("lastValue") != [1, 0, 0.83, 0]:
    raise SystemExit(f"OpenAI completion values mismatch: {signal!r}")
' "$payload"
}

assert_openai_status_keyless() {
  local payload="$1"
  python3 -c '
import json, sys
data = json.loads(sys.argv[1])
if data.get("hasApiKey") is not False or data.get("reachable") is not True:
    raise SystemExit(f"OpenAI status without a key should ask the endpoint: {data!r}")
' "$payload"
}

assert_openai_dispatch_contract() {
  local payload="$1"
  python3 -c '
import json, sys
data = json.loads(sys.argv[1])
if data.get("success") is not True:
    raise SystemExit(f"OpenAI contract dispatch failed: {data!r}")
response = data.get("response", {})
if response.get("receivedTextFormat"):
    raise SystemExit(f"nemotron-3-nano was sent a text.format: {response!r}")
if "Respond with ONLY one JSON object" not in response.get("receivedInstructions", ""):
    raise SystemExit(f"completion contract missing from instructions: {response!r}")
if response.get("receivedAuthorization") is not False:
    raise SystemExit(f"a bearer was sent with no OPENAI_API_KEY: {response!r}")
' "$payload"
}

assert_openai_dispatch_failure() {
  local payload="$1"
  python3 -c '
import json, sys
raw = sys.argv[1]
body, status = raw.rsplit("\n", 1)
data = json.loads(body)
if status != "502":
    raise SystemExit(f"expected HTTP 502 for invalid provider output, got {status}: {data!r}")
if data.get("success") is not False:
    raise SystemExit(f"expected failed dispatch body: {data!r}")
if "missing required JSON pointer: /actionClass" not in data.get("error", ""):
    raise SystemExit(f"unexpected validation error: {data!r}")
receipt = data.get("receipt", {})
if receipt.get("status") != "failed" or receipt.get("adapter") != "openai":
    raise SystemExit(f"failed receipt mismatch: {receipt!r}")
' "$payload"
}

post_machine() {
  local payload="$1"
  curl -sf -X POST "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/machines" \
    -H "Content-Type: application/json" \
    -d "$payload" >/dev/null
}

[ -x bin/reality_engine_server ] || { echo "bin/reality_engine_server missing; run make first" >&2; exit 1; }
[ -x bin/perception_engine_server ] || { echo "bin/perception_engine_server missing; run make first" >&2; exit 1; }
[ -x bin/reality_engine_cli ] || { echo "bin/reality_engine_cli missing; run make first" >&2; exit 1; }
[ -d "$MACHINES_DIR" ] || { echo "Machine directory not found: $MACHINES_DIR" >&2; exit 1; }

echo "E2E service boundary test"
echo "  Reality Engine port:    $REALITY_ENGINE_E2E_PORT"
echo "  Perception Engine port: $PERCEPTION_ENGINE_E2E_PORT"

bin/reality_engine_server "$REALITY_ENGINE_E2E_PORT" "$MACHINES_DIR" "$VECTOR_DIMENSION" >/tmp/reality_engine_e2e.log 2>&1 &
REALITY_PID="$!"
wait_for_http "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/health" "Reality Engine"

python3 tests/openai_stub_server.py "$OPENAI_STUB_E2E_PORT" >/tmp/openai_stub_e2e.log 2>&1 &
OPENAI_STUB_PID="$!"
wait_for_http "http://localhost:${OPENAI_STUB_E2E_PORT}/v1/models" "OpenAI stub"

curl -sf "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/machines" | assert_machine_count_gt_zero

# ── /api/config reports the space as it stands, not the launch seed ──────────
#
# The launch value seeds the perceptual space; add_machine grows it to fit every
# machine's declared mapping. This route reported the seed, because it read the
# server's own member rather than the runtime that owns the space — so a universe
# seeded at 7680 and grown to 16944 reported 7680 forever (RealityEngine_CI#422).
#
# This asserts the reported width covers every resident machine's regions. Not a
# fixed number: the corpus grows, and a test asserting 16944 would fail on the
# next machine added rather than on the defect.
python3 - "http://localhost:${REALITY_ENGINE_E2E_PORT}" <<'DIM_PY'
import json, sys, urllib.request

base = sys.argv[1]
def get(path):
    with urllib.request.urlopen(base + path, timeout=60) as r:
        return json.load(r)

reported = get("/api/config").get("eventDimension")
if not isinstance(reported, int):
    raise SystemExit(f"/api/config eventDimension is {reported!r}, not an integer")

machines = get("/api/machines")
machines = machines.get("machines", machines)
required, furthest = 0, None
for m in machines:
    mapping = m.get("perceptualMapping") or {}
    for key in ("input", "output"):
        region = mapping.get(key) or {}
        try:
            end = int(region["offset"]) + int(region["length"])
        except (KeyError, TypeError, ValueError):
            continue
        if end > required:
            required, furthest = end, f"{m.get('name')!r} {key} {region}"

if required == 0:
    raise SystemExit("no machine declared a region — cannot check the reported width")
if reported < required:
    raise SystemExit(
        f"/api/config reports eventDimension={reported}, but a resident machine "
        f"maps to {required} ({furthest}). The space grew and the report did "
        f"not — this is the seed being reported as the dimension "
        f"(RealityEngine_CI#422).")
print(f"  /api/config: eventDimension={reported} covers the furthest resident "
      f"region {required} ({furthest})")
DIM_PY

# ── The export is a corpus document and must satisfy the corpus schema ────────
#
# GET /api/machines/:id/export returns `{version: "1.0.0", machine: {...}}`,
# which is exactly RealityEngine_Machines/schemas/machine.schema.json. The
# payload claims to be a corpus file, so it has to validate as one — and it did
# not, in two ways, both from exporting this engine's INTERNAL form rather than
# the document (RealityEngine_CI#436):
#
#   arbiterRule='passthrough'   against   enum: ["PASSTHROUGH"]
#   inputSequences inside metadata, where the schema declares it at machine level
#
# Checked against the real schema rather than a restatement of it: a copy here
# would drift from the corpus and start asserting the wrong shape.
python3 - "http://localhost:${REALITY_ENGINE_E2E_PORT}" "${MACHINES_DIR}/../schemas/machine.schema.json" <<'SCHEMA_PY'
import json, sys, urllib.request
from pathlib import Path

base, schema_path = sys.argv[1], Path(sys.argv[2])
if not schema_path.exists():
    print(f"  skipped: no corpus schema at {schema_path}")
    raise SystemExit(0)

schema = json.loads(schema_path.read_text())
machine_def = schema["$defs"]["machine"]
enum      = machine_def["properties"]["arbiterRule"].get("enum") or []
required  = machine_def.get("required") or []
declared_at_machine_level = "inputSequences" in machine_def["properties"]


def get(path):
    with urllib.request.urlopen(base + path, timeout=60) as r:
        return json.load(r)


machines = get("/api/machines")
machines = machines.get("machines", machines)
probe = next((m for m in machines
              if m.get("sequenceCount", len(m.get("sequenceIds") or []))), None)
if probe is None:
    raise SystemExit("no machine with sequences to export")

payload = get(f"/api/machines/{probe['id']}/export")
if payload.get("version") is None or "machine" not in payload:
    raise SystemExit(f"export is not a {{version, machine}} envelope: {sorted(payload)}")

m = payload["machine"]
errors = []

if enum and m.get("arbiterRule") not in enum:
    errors.append(f"arbiterRule={m.get('arbiterRule')!r} is not in the schema enum {enum}")

for field in required:
    if field not in m:
        errors.append(f"missing schema-required field {field!r}")

if declared_at_machine_level:
    meta = m.get("metadata") or {}
    if "inputSequences" in meta and "inputSequences" not in m:
        errors.append("inputSequences is carried in metadata; the schema declares "
                      "it at machine level")

if errors:
    raise SystemExit("export does not satisfy machine.schema.json:\n  " +
                     "\n  ".join(errors))

# And it must survive re-ingestion AS a corpus document — not merely survive as
# an opaque metadata blob, which is how the old placement round-tripped.
before = len(m.get("inputSequences") or [])
req = urllib.request.Request(base + "/api/machines", data=json.dumps(payload).encode(),
                             headers={"Content-Type": "application/json"}, method="POST")
with urllib.request.urlopen(req, timeout=60) as r:
    reingested = json.load(r)["machine"]
again = get(f"/api/machines/{reingested['id']}/export")["machine"]
after = len(again.get("inputSequences") or [])
if before != after or (before == 0 and (m.get("metadata") or {}).get("inputSequences")):
    raise SystemExit(f"inputSequences did not survive re-ingestion at machine level: "
                     f"{before} -> {after}")

# Exporting must not CONSUME anything. Converting the internal form to the
# corpus document moves inputSequences out of metadata, and doing that in place
# mutates the stored machine: the first export carries them and every export
# after it returns none. That is what happened in the LSP implementation of this
# same change — export #1 carried 3, #2 and #3 carried 0 — and the round-trip
# check above does not catch it, because it re-exports the NEW machine, which
# has its own metadata. Only exporting the SAME machine twice shows it.
second = get(f"/api/machines/{probe['id']}/export")["machine"]
again = len(second.get("inputSequences") or [])
if again != before:
    raise SystemExit(f"exporting consumed state: the same machine gave {before} "
                     f"inputSequences then {again}")

# Leave the engine as found. The re-ingested copy took "<name> v2", and the
# residency check below picks its probe the same way and asserts that a conflict
# is versioned to exactly v2. While the first resident machine was one this
# section happened not to pick, that held; once the arbitration machines sorted
# first (RealityEngine_Machines 3ba35f7a) both sections chose the same machine
# and residency saw v3 — correct engine behaviour, reported as a failure.
req = urllib.request.Request(base + f"/api/machines/{reingested['id']}", method="DELETE")
with urllib.request.urlopen(req, timeout=60):
    pass

print(f"  export: valid corpus document (arbiterRule={m['arbiterRule']!r}, "
      f"{before} inputSequences at machine level, round-trips, repeatable)")
SCHEMA_PY

# ── POST /api/machines always ingests; a conflict is versioned and reallocated ─
#
# SURFACE_SPEC, "POST /api/machines always ingests". The route used to mint a
# fresh id and keep the requested name, so two resident machines answered to one
# name — and a caller's bad retry became corrupted engine state that went
# unnoticed until a count mismatch (RealityEngine_CI#357).
#
# It must never reject and never replace. The conflict is resolved by versioning
# the REQUESTED name and allocating fresh regions, and the response has to report
# what was ingested, because that is the caller's only way to find out.
python3 - "http://localhost:${REALITY_ENGINE_E2E_PORT}" <<'INGEST_PY'
import json, sys, urllib.request

base = sys.argv[1]


def get(path):
    with urllib.request.urlopen(base + path, timeout=60) as r:
        return json.load(r)


def post(body):
    req = urllib.request.Request(base + "/api/machines", data=json.dumps(body).encode(),
                                 headers={"Content-Type": "application/json"},
                                 method="POST")
    with urllib.request.urlopen(req, timeout=60) as r:
        return json.load(r)


def machines():
    m = get("/api/machines")
    return m.get("machines", m)


def regions(m):
    pm = m.get("perceptualMapping") or {}
    out = []
    for key in ("input", "output"):
        region = pm.get(key)
        if region:
            out.append((int(region["offset"]), int(region["offset"]) + int(region["length"])))
    return out


def overlaps(a, b):
    return a[0] < b[1] and b[0] < a[1]


# A machine with a mapping and sequences, posted twice.
probe = next((m for m in machines()
              if (m.get("perceptualMapping") or {}).get("input")
              and m.get("sequenceCount", len(m.get("sequenceIds") or []))), None)
if probe is None:
    raise SystemExit("no resident machine with a mapping to conflict against")

detail = get(f"/api/machines/{probe['id']}")
body = detail.get("machine", detail)
requested_name = body["name"]
declared = dict(body["perceptualMapping"])
body = {k: v for k, v in body.items() if k != "id"}

before_names = sorted(m["name"] for m in machines())

first = post(dict(body))
ingested = first["machine"]

# 1. It ingested. Not 4xx, not a replacement.
if ingested["name"] == requested_name:
    raise SystemExit(f"name was not versioned: still {requested_name!r}")
if ingested["name"] != f"{requested_name} v2":
    raise SystemExit(f"expected {requested_name + ' v2'!r}, got {ingested['name']!r}")

# 2. The resident machine is untouched — same id, same name, same regions.
still = get(f"/api/machines/{probe['id']}")
still = still.get("machine", still)
if still["name"] != requested_name or still["perceptualMapping"] != declared:
    raise SystemExit(f"the RESIDENT machine was modified: {still['name']!r} {still['perceptualMapping']}")

# 3. The declared regions were NOT reused, and overlap nothing resident.
if ingested["perceptualMapping"] == declared:
    raise SystemExit("the conflicted machine kept the declared mapping; it must be reallocated")
for region in regions(ingested):
    for other in machines():
        if other["id"] == ingested["id"]:
            continue
        for existing in regions(other):
            if overlaps(region, existing):
                raise SystemExit(
                    f"allocated region {region} overlaps {other['name']!r} at {existing}")

# 4. A second conflict takes v3, not v2 again.
second = post(dict(body))["machine"]
if second["name"] != f"{requested_name} v3":
    raise SystemExit(f"expected {requested_name + ' v3'!r}, got {second['name']!r}")
for region in regions(second):
    for existing in regions(ingested):
        if overlaps(region, existing):
            raise SystemExit(f"v3 region {region} overlaps v2 at {existing}")

# 5. Both are resident alongside the original — nothing was replaced.
after = sorted(m["name"] for m in machines())
for expected in (requested_name, f"{requested_name} v2", f"{requested_name} v3"):
    if expected not in after:
        raise SystemExit(f"{expected!r} is not resident after ingestion")
if len(after) != len(before_names) + 2:
    raise SystemExit(f"expected 2 new machines, went from {len(before_names)} to {len(after)}")

# 6. The version sequence continues; suffixes do not nest.
#
# A caller re-posting what it received must not drift. Appending to the
# requested name verbatim gives "Foo v2 v2", then "Foo v2 v2 v2"; the base is
# recovered so one sequence serves the machine however the caller addresses it.
echoed = dict(body)
echoed["name"] = f"{requested_name} v2"
again = post(echoed)["machine"]
if " v2 v" in again["name"] or again["name"].count(" v") > 1:
    raise SystemExit(f"version suffixes nested: {again['name']!r}")
if again["name"] != f"{requested_name} v4":
    raise SystemExit(f"expected {requested_name + ' v4'!r}, got {again['name']!r}")

# A versioned name that is NOT resident is taken as requested — the base is
# consulted only to number a conflict, never to rewrite a name that has none.
spare = dict(body)
spare["name"] = f"{requested_name} v9"
taken = post(spare)["machine"]
if taken["name"] != f"{requested_name} v9":
    raise SystemExit(f"a non-resident versioned name was rewritten to {taken['name']!r}")

# 7. Residency is runtime state: DELETE frees the name.
#
# Versioning answers a collision at the moment of ingestion; it is not a
# permanent mark on a name. Remove every machine holding it and the next POST is
# not a conflict — no suffix, and the DECLARED mapping is honoured rather than a
# fresh allocation.
for victim in (requested_name, f"{requested_name} v2", f"{requested_name} v3",
               f"{requested_name} v4", f"{requested_name} v9"):
    mid = next((m["id"] for m in machines() if m["name"] == victim), None)
    if mid:
        req = urllib.request.Request(base + f"/api/machines/{mid}", method="DELETE")
        urllib.request.urlopen(req, timeout=60).read()

if any(m["name"] == requested_name for m in machines()):
    raise SystemExit(f"{requested_name!r} still resident after DELETE")

freed = post(dict(body))["machine"]
if freed["name"] != requested_name:
    raise SystemExit(
        f"DELETE did not free the name: re-POST produced {freed['name']!r}, "
        f"expected {requested_name!r}")
if freed["perceptualMapping"] != declared:
    raise SystemExit(
        f"a non-conflicting POST must honour the declared mapping; "
        f"got {freed['perceptualMapping']} for declared {declared}")

print(f"  POST /api/machines: {requested_name!r} -> v2 {regions(ingested)}, v3 {regions(second)}; "
      f"original untouched; DELETE frees the name and restores the declared mapping")
INGEST_PY

# ── POST /api/machines keeps a declared id that no resident machine holds ────
#
# SURFACE_SPEC, "POST /api/machines keeps a declared id" (owner decision
# 2026-10-18). A machine whose body declares an id is ingested under that id when
# no resident machine holds it; otherwise, and with no declared id, the engine
# mints one. This route minted for every POST while LSP kept the declared id, so
# a machine loaded at runtime had a different identity on each engine.
python3 - "http://localhost:${REALITY_ENGINE_E2E_PORT}" <<'DECLARED_ID_PY'
import json, sys, urllib.request

base = sys.argv[1]


def call(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(base + path, data=data, method=method,
                                 headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=60) as r:
        raw = r.read()
        return json.loads(raw) if raw else {}


listing = call("GET", "/api/machines")
machines = listing.get("machines", listing) if isinstance(listing, dict) else listing
template = call("GET", f"/api/machines/{machines[0]['id']}")
template = template.get("machine", template)
body = json.loads(json.dumps(template))
body["name"] = "E2E Declared Id Probe"
body["id"] = "e2e-declared-id-probe"

first = call("POST", "/api/machines", body)["machine"]
if first["id"] != "e2e-declared-id-probe":
    raise SystemExit(f"a declared id no resident machine holds was not kept: got {first['id']!r}")

second = call("POST", "/api/machines", body)["machine"]
if second["id"] == "e2e-declared-id-probe":
    raise SystemExit("a declared id already held was reused: the resident machine was replaced")
if second["name"] != "E2E Declared Id Probe v2":
    raise SystemExit(f"the re-post was not versioned: {second['name']!r}")
resident = call("GET", "/api/machines/e2e-declared-id-probe")
resident = resident.get("machine", resident)
if resident["name"] != "E2E Declared Id Probe":
    raise SystemExit(f"the resident machine was modified: {resident['name']!r}")

for mid in (second["id"], "e2e-declared-id-probe"):
    call("DELETE", f"/api/machines/{mid}")
print("  declared id: kept when free; a held one is minted and the resident machine untouched")
DECLARED_ID_PY

# ── The per-machine process routes actually process ──────────────────────────
#
# These answered 200 with `sequenceResults: {}` and `totalInputs: 0` for every
# machine, because they called process_input on the server's machine registry
# copy and every machine registry copy carries transitionsInhibited (RealityEngine_CI#254 fixed
# only the engine-wide route). Nothing caught it: the reply is well formed, and
# "no sequence matched" is a legitimate answer — it is only wrong because it is
# the answer to every input on every machine.
#
# So this drives a machine with its OWN declared first input and asserts it saw
# something. Asserting the shape would have passed throughout.
python3 - "http://localhost:${REALITY_ENGINE_E2E_PORT}" <<'PROCESS_PY'
import json, sys, urllib.request

base = sys.argv[1]


def get(path):
    with urllib.request.urlopen(base + path, timeout=60) as r:
        return json.load(r)


def post(path, body):
    req = urllib.request.Request(base + path, data=json.dumps(body).encode(),
                                 headers={"Content-Type": "application/json"},
                                 method="POST")
    with urllib.request.urlopen(req, timeout=60) as r:
        return json.load(r)


machines = get("/api/machines")
machines = machines.get("machines", machines)

# A machine with sequences and a declared input width, so a zero vector of that
# width is a well-formed event for it.
probe = next((m for m in machines
              if (m.get("perceptualMapping") or {}).get("input", {}).get("length")
              and m.get("sequenceCount", len(m.get("sequenceIds") or []))), None)
if probe is None:
    raise SystemExit("no machine with sequences and an input mapping to probe")

width = probe["perceptualMapping"]["input"]["length"]
event = [0.0] * width

for route in ("process", "whatif"):
    body = post(f"/api/machines/{probe['id']}/{route}", {"inputEvent": event})
    meta = body.get("arbiterMetadata") or {}
    results = body.get("sequenceResults")
    if results is None or meta.get("totalInputs") is None:
        raise SystemExit(f"{route}: malformed reply for {probe['name']!r}: {body!r}")
    if meta["totalInputs"] == 0 and not results:
        raise SystemExit(
            f"{route}: {probe['name']!r} evaluated no sequences — totalInputs=0, "
            f"sequenceResults={{}}. This is what an inhibited machine registry "
            f"copy returns for every input (RealityEngine_CI#254).")
    print(f"  {route}: {probe['name']!r} evaluated {len(results)} sequence(s), "
          f"totalInputs={meta['totalInputs']}")

# What-if persists nothing: the machine as declared must be unchanged by it.
before = get(f"/api/machines/{probe['id']}")
post(f"/api/machines/{probe['id']}/whatif", {"inputEvent": event})
if get(f"/api/machines/{probe['id']}") != before:
    raise SystemExit("whatif mutated the machine it was asked about")
print("  whatif: persisted nothing")
PROCESS_PY

curl -sf "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/demo/multi-step" >/dev/null
curl -sf "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/demo/data-center" >/dev/null
curl -sf "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/demo/kleene-star" >/dev/null

curl -sf -X POST "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/vectors" \
  -H "Content-Type: application/json" \
  -d '{"id":"e2e-search-vector","elements":[{"value":1},{"value":0}]}' >/dev/null
search_hit="$(curl -sf -X POST "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/vectors/search" -H "Content-Type: application/json" -d '{"vector":[1,0],"threshold":0.99,"limit":10}')"
assert_result_count "$search_hit" 1
search_miss="$(curl -sf -X POST "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/vectors/search" -H "Content-Type: application/json" -d '{"vector":[0,1],"threshold":0.99,"limit":10}')"
assert_result_count "$search_miss" 0

perceive_payload="$(python3 -c 'import json, sys; dimension = int(sys.argv[1]); print(json.dumps({"vector":[0] * dimension,"matchAlgorithm":"equals","compact":True}))' "$VECTOR_DIMENSION")"
curl -sf -X POST "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/perceive" \
  -H "Content-Type: application/json" \
  -d "$perceive_payload" >/dev/null

# PE_SOURCE_BOOTSTRAP=auto registers the corpus test integration at boot, which
# is what makes the source assertion below meaningful: the set is declared by a
# registration event, not materialised by the read that follows it
# (RealityEngine_CPP#40). The declaration checks at the end of this script boot
# a second PE without the flag and assert the complementary case.
INTEGRATIONS_CONFIG="config/integrations.example.json" \
  TRIGGERS_ENABLED=true \
  PE_SOURCE_BOOTSTRAP=auto \
  OPENAI_BASE_URL="http://localhost:${OPENAI_STUB_E2E_PORT}/v1" \
  OPENAI_MODEL="gpt-5" \
  bin/perception_engine_server "$PERCEPTION_ENGINE_E2E_PORT" "http://localhost:${REALITY_ENGINE_E2E_PORT}" "$LOCAL_AI_API_URL" "$LOCAL_AI_MACHINES_DIR" "$VECTOR_DIMENSION" >/tmp/perception_engine_e2e.log 2>&1 &
PERCEPTION_PID="$!"
wait_for_http "http://localhost:${PERCEPTION_ENGINE_E2E_PORT}/api/health" "Perception Engine"

expected_test_sources="$(expected_machine_test_source_count)"
startup_sources="$(curl -sf "http://localhost:${PERCEPTION_ENGINE_E2E_PORT}/api/sources")"
assert_machine_test_sources "$startup_sources" "$expected_test_sources"

PE_URL="http://localhost:${PERCEPTION_ENGINE_E2E_PORT}"
integration_status="$(bin/reality_engine_cli pe integrations-status --pe-url "$PE_URL")"
assert_integration_registry_loaded "$integration_status"
bin/reality_engine_cli pe ollama-status --pe-url "$PE_URL" >/dev/null
bin/reality_engine_cli pe openai-status --pe-url "$PE_URL" >/dev/null
bin/reality_engine_cli pe healthkit-status --pe-url "$PE_URL" >/dev/null
bin/reality_engine_cli pe carekit-status --pe-url "$PE_URL" >/dev/null

healthkit_payload="$(bin/reality_engine_cli pe healthkit-ingest --pe-url "$PE_URL" --sample-type step-count --source-mapping-id healthkit-activity --unit count --values 1,0,0.9,0)"
assert_healthkit_ingest_success "$healthkit_payload"
carekit_payload="$(bin/reality_engine_cli pe carekit-ingest --pe-url "$PE_URL" --sample-type task-adherence --source-mapping-id carekit-task --task-id morning-medication --care-plan-id care-plan-a --values 1,0,0.8,0.95)"
assert_carekit_ingest_success "$carekit_payload"

curl -sf -X POST "http://localhost:${PERCEPTION_ENGINE_E2E_PORT}/api/sources" \
  -H "Content-Type: application/json" \
  -d '{"id":"e2e-dispatch-source","type":"test","name":"E2E Dispatch Source","active":true,"region":{"offset":492,"length":4},"inputs":[[0,1,0,1]],"loop":false}' >/dev/null

push_payload="$(curl -sf -X POST "http://localhost:${PERCEPTION_ENGINE_E2E_PORT}/api/push" -H "Content-Type: application/json" -d '{"compact":true}')"
assert_push_success "$push_payload"
dispatch_id="$(bin/reality_engine_cli pe dispatch-ledger --pe-url "$PE_URL" | first_dispatch_record_id)"
bin/reality_engine_cli pe dispatch-read "$dispatch_id" --pe-url "$PE_URL" >/dev/null
dispatch_update="$(bin/reality_engine_cli pe dispatch-update "$dispatch_id" --pe-url "$PE_URL" --status delivered --adapter e2e --external-run-id run-e2e --increment-attempts)"
assert_dispatch_update_success "$dispatch_update"
openai_failure="$(curl -sS -X POST "${PE_URL}/api/integrations/openai/dispatch" -H "Content-Type: application/json" -d '{"id":"'"$dispatch_id"'","prompt":"MISSING_ACTION_CLASS","triggerPush":false}' -w '\n%{http_code}')"
assert_openai_dispatch_failure "$openai_failure"
openai_success="$(curl -sf -X POST "${PE_URL}/api/integrations/openai/dispatch" -H "Content-Type: application/json" -d '{"id":"'"$dispatch_id"'","triggerPush":false}')"
assert_openai_dispatch_success "$openai_success"
# No OPENAI_API_KEY is set: the key is optional and status asks the endpoint
# anyway (RealityEngine_CI#692). The universe model takes no schema, so its
# dispatch carries the completion contract in instructions (RealityEngine_CI#693).
assert_openai_status_keyless "$(curl -sf "${PE_URL}/api/integrations/openai/status")"
openai_contract="$(curl -sf -X POST "${PE_URL}/api/integrations/openai/dispatch" -H "Content-Type: application/json" -d '{"id":"'"$dispatch_id"'","model":"nemotron-3-nano:4b-mlx","triggerPush":false}')"
assert_openai_dispatch_contract "$openai_contract"

completion_downstream='{"version":"1.0.0","machine":{"name":"E2E Async Completion Consumer","description":"Consumes async agent completion source after dispatch record delivery","arbiterRule":"PASSTHROUGH","perceptualMapping":{"input":{"offset":4200,"length":4},"output":{"offset":4710,"length":2}},"sequences":[{"id":"e2e-async-completion-seq","name":"completion source drives downstream transition","events":[{"id":"e2e-async-completion-ready","elements":[{"value":1,"comparatorType":"equals"},{"value":0,"comparatorType":"equals"},{"value":0.75,"comparatorType":"equals"},{"value":0,"comparatorType":"equals"}],"isInitial":true,"outputEvents":[{"id":"e2e-async-completion-out","vector":[1,0],"metadata":{"boundary":"agent completion consumed"}}]}]}]}}'
post_machine "$completion_downstream"

# The OpenAI dispatch above already committed a completion through this same
# mapping, as sensor agent.<agent>.completion, so [4200:4204] already holds
# [1,0,0.83,0]. Overlapping sources compose last-writer-wins in canonical
# (name, id) order, which is the cross-runtime rule (assemble_vector), and
# "agent:openai/..." sorts after "agent:e2e/...", so that stale completion
# would win and the consumer below, which matches 0.75 exactly, could never
# fire (RealityEngine_CPP#144). Retire every prior writer of the lane, so this
# step measures the completion it commits and nothing left over from earlier.
clear_region_sources "$PE_URL" 4200 4
completion_payload="$(bin/reality_engine_cli pe completion --pe-url "$PE_URL" --provider e2e --agent e2e --source-mapping-id agent-completion-risk --correlation-id e2e-correlation --values 1,0,0.75,0)"
assert_completion_success "$completion_payload"
completion_step="$(curl -sf -X POST "http://localhost:${PERCEPTION_ENGINE_E2E_PORT}/api/push" -H "Content-Type: application/json" -d '{"compact":true}')"
assert_merge_region "$completion_step" 4710 2
echo "RealityEngine_CPP async completion e2e tests passed"

chain_a='{"version":"1.0.0","machine":{"name":"E2E Chain A","description":"First machine in PE-to-RE stream propagation test","arbiterRule":"PASSTHROUGH","perceptualMapping":{"input":{"offset":4600,"length":2},"output":{"offset":4602,"length":2}},"sequences":[{"id":"e2e-chain-a-seq","name":"A input stream emits B input","events":[{"id":"e2e-chain-a-start","elements":[{"value":1,"threshold":0.5},{"value":0,"threshold":0.5}],"isInitial":true,"nextEventIds":["e2e-chain-a-output"]},{"id":"e2e-chain-a-output","elements":[{"value":0,"threshold":0.5},{"value":1,"threshold":0.5}],"isInitial":false,"outputEvents":[{"id":"e2e-chain-a-out","vector":[1,0],"metadata":{"boundary":"A->B"}}]}]}]}}'
chain_b='{"version":"1.0.0","machine":{"name":"E2E Chain B","description":"Second machine in PE-to-RE stream propagation test","arbiterRule":"PASSTHROUGH","perceptualMapping":{"input":{"offset":4602,"length":2},"output":{"offset":4604,"length":2}},"sequences":[{"id":"e2e-chain-b-seq","name":"B consumes A output and emits C input","events":[{"id":"e2e-chain-b-output","elements":[{"value":1,"threshold":0.5},{"value":0,"threshold":0.5}],"isInitial":true,"outputEvents":[{"id":"e2e-chain-b-out","vector":[1,0],"metadata":{"boundary":"B->C"}}]}]}]}}'
chain_c='{"version":"1.0.0","machine":{"name":"E2E Chain C","description":"Third machine in PE-to-RE stream propagation test","arbiterRule":"PASSTHROUGH","perceptualMapping":{"input":{"offset":4604,"length":2},"output":{"offset":4606,"length":2}},"sequences":[{"id":"e2e-chain-c-seq","name":"C consumes B output and emits terminal output","events":[{"id":"e2e-chain-c-output","elements":[{"value":1,"threshold":0.5},{"value":0,"threshold":0.5}],"isInitial":true,"outputEvents":[{"id":"e2e-chain-c-out","vector":[1,0],"metadata":{"boundary":"C terminal"}}]}]}]}}'

# The chain used to sit at a fixed [4600:4608]. The corpus has grown into it:
# SocialIsolationAccessInterconnect reads [4602:4616], and with
# PE_SOURCE_BOOTSTRAP=auto its interned test source rewrites B's input on every
# step, so B never saw A's output (RealityEngine_CPP#144, masked until the
# completion assertion above passed). Place the chain past the furthest region
# any resident machine declares, where no corpus source can write.
chain_base="$(curl -sf "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/config" | python3 -c 'import json,sys; d=int(json.load(sys.stdin)["eventDimension"]); print(((d + 15) // 16) * 16 + 16)')"
chain_a="$(relocate_chain "$chain_a" "$chain_base")"
chain_b="$(relocate_chain "$chain_b" "$chain_base")"
chain_c="$(relocate_chain "$chain_c" "$chain_base")"

post_machine "$chain_a"
post_machine "$chain_b"
post_machine "$chain_c"

curl -sf -X POST "http://localhost:${PERCEPTION_ENGINE_E2E_PORT}/api/sources" \
  -H "Content-Type: application/json" \
  -d '{"id":"e2e-chain-source","type":"test","name":"E2E Chain Source","active":true,"region":{"offset":'"$chain_base"',"length":2},"inputs":[[1,0],[0,1]],"loop":false}' >/dev/null

curl -sf -X POST "http://localhost:${PERCEPTION_ENGINE_E2E_PORT}/api/push" -H "Content-Type: application/json" -d '{"compact":true}' >/dev/null
chain_step_2="$(curl -sf -X POST "http://localhost:${PERCEPTION_ENGINE_E2E_PORT}/api/push" -H "Content-Type: application/json" -d '{"compact":true}')"
assert_merge_region "$chain_step_2" "$((chain_base + 2))" 2

chain_step_3="$(curl -sf -X POST "http://localhost:${PERCEPTION_ENGINE_E2E_PORT}/api/push" -H "Content-Type: application/json" -d '{"compact":true}')"
assert_merge_region "$chain_step_3" "$((chain_base + 4))" 2

chain_step_4="$(curl -sf -X POST "http://localhost:${PERCEPTION_ENGINE_E2E_PORT}/api/push" -H "Content-Type: application/json" -d '{"compact":true}')"
assert_merge_region "$chain_step_4" "$((chain_base + 6))" 2

echo "RealityEngine_CPP chained stream e2e tests passed"

# ── CORS header checks ────────────────────────────────────────────────────────
cors_origin="$(curl -si -H 'Origin: http://127.0.0.1:8088' \
  "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/engine/stats" \
  | tr -d '\r' | grep -i '^access-control-allow-origin:' | head -1)"
if [[ -z "$cors_origin" ]]; then
  echo "CORS: GET /api/engine/stats missing Access-Control-Allow-Origin" >&2; exit 1
fi

options_status="$(curl -si -X OPTIONS \
  -H 'Origin: http://127.0.0.1:8088' \
  -H 'Access-Control-Request-Method: GET' \
  -H 'Access-Control-Request-Headers: accept' \
  "http://localhost:${REALITY_ENGINE_E2E_PORT}/api/engine/stats" \
  | tr -d '\r' | head -1)"
if [[ "$options_status" != *" 204 "* && "$options_status" != *" 200 "* ]]; then
  echo "CORS: OPTIONS /api/engine/stats returned unexpected status: ${options_status}" >&2; exit 1
fi
echo "RealityEngine_CPP CORS e2e tests passed"

# ── source declaration & reset validation ─────────────────────────────────────
#
# RealityEngine_CPP#40 and #41, against the settled contract in
# RealityEngine_CI#163. A second PE is booted with the corpus test integration
# unregistered, so the declared set starts empty. It runs last and on its own
# port because it pushes and resets, and neither should be able to disturb the
# assertions above.
#
# PE_SOURCE_BOOTSTRAP=off is passed explicitly. This block used to pass no flag
# at all and rely on the default being off; #46 inverted that default to on, so
# "no flag" started meaning "intern the corpus" and this asserted 0 against
# 1328. The intent was always "bootstrap off", so it now says so rather than
# depending on which way the default currently points.
DECL_PE_URL="http://localhost:${DECLARATION_PE_E2E_PORT}"
PE_SOURCE_BOOTSTRAP=off \
bin/perception_engine_server "$DECLARATION_PE_E2E_PORT" "http://localhost:${REALITY_ENGINE_E2E_PORT}" "$LOCAL_AI_API_URL" "$LOCAL_AI_MACHINES_DIR" "$VECTOR_DIMENSION" >/tmp/perception_engine_declaration_e2e.log 2>&1 &
DECLARATION_PE_PID="$!"
wait_for_http "${DECL_PE_URL}/api/health" "Perception Engine (declaration)"

# Nothing registered, so nothing declared. This used to report one test source
# per RE machine, because the read itself materialised them.
assert_test_source_count "$(curl -sf "${DECL_PE_URL}/api/sources")" 0 "boot with bootstrap off"

# Reads report state; they do not declare. Repeating them must not move the
# count off zero — the four-run drift in #40 (1, 809, 639, 544 sources needing
# activation across identical operations) was read timing, not state.
curl -sf "${DECL_PE_URL}/api/state" >/dev/null
curl -sf "${DECL_PE_URL}/api/machines" >/dev/null
curl -sf "${DECL_PE_URL}/api/sources" >/dev/null
assert_test_source_count "$(curl -sf "${DECL_PE_URL}/api/sources")" 0 "after reads"

# Nor does a push. The corpus sync used to run on every push, which is what
# #35's definition-change guard was added to contain; the guard stays, but the
# push path no longer touches membership at all.
curl -sf -X POST "${DECL_PE_URL}/api/push" -H "Content-Type: application/json" -d '{"compact":true}' >/dev/null
assert_test_source_count "$(curl -sf "${DECL_PE_URL}/api/sources")" 0 "after push"

# Registering the integration dynamically declares the set, immediately and
# completely.
curl -sf -X POST "${DECL_PE_URL}/api/sources/bootstrap-from-machines" >/dev/null
declared_sources="$(curl -sf "${DECL_PE_URL}/api/sources")"
assert_machine_test_sources "$declared_sources" "$expected_test_sources"
echo "RealityEngine_CPP source declaration e2e tests passed"

# Reset acceptance (#41): a sensor fed a value with a short TTL, left to expire,
# must report active:false after the reset — and must still be declared, with
# its last value intact.
#
# Registration asks for active:true and must not get it: a sensor's activity is
# traceable to an ingress event, and none has happened yet.
curl -sf -X POST "${DECL_PE_URL}/api/sources" \
  -H "Content-Type: application/json" \
  -d '{"id":"e2e-expiring-sensor","type":"sensor","name":"E2E Expiring Sensor","sensorId":"e2e.expiring","active":true,"region":{"offset":4800,"length":2},"ttlMs":200}' >/dev/null
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-expiring-sensor" false "declared but never fed"
curl -sf -X POST "${DECL_PE_URL}/api/sensors/e2e.expiring" \
  -H "Content-Type: application/json" \
  -d '{"values":[1,0]}' >/dev/null
# The value earns it.
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-expiring-sensor" true "after ingress"
sleep 0.6
curl -sf -X POST "${DECL_PE_URL}/api/reset" -H "Content-Type: application/json" -d '{}' >/dev/null
assert_source_inactive "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-expiring-sensor"

# Activation is earned; deactivation is not (#43). The defect was in the route
# wiring, not the engine: PATCH round-trips through add_source, which derives a
# sensor's flag from value liveness, so the pause was computed away and the
# caller got 200 with no change. That is only visible over HTTP.
curl -sf -X POST "${DECL_PE_URL}/api/sensors/e2e.expiring" \
  -H "Content-Type: application/json" \
  -d '{"values":[1,0]}' >/dev/null
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-expiring-sensor" true "re-fed before pause"

curl -sf -X PATCH "${DECL_PE_URL}/api/sources/e2e-expiring-sensor" \
  -H "Content-Type: application/json" -d '{"active":false}' >/dev/null
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-expiring-sensor" false "paused over HTTP"

# The other direction stays closed: asking to be active does not make it so.
# This sensor's TTL is 200ms and it has not been fed since, so the only thing
# that could turn it active is the caller asserting it.
sleep 0.4
curl -sf -X PATCH "${DECL_PE_URL}/api/sources/e2e-expiring-sensor" \
  -H "Content-Type: application/json" -d '{"active":true}' >/dev/null
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-expiring-sensor" false "asserting active is still refused"

# And ingress still re-earns it, so a pause is not a trap.
curl -sf -X POST "${DECL_PE_URL}/api/sensors/e2e.expiring" \
  -H "Content-Type: application/json" \
  -d '{"values":[0,1]}' >/dev/null
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-expiring-sensor" true "re-earned after pause"

# Same asymmetry on create: source_from_json parses lastValue for sensors, so a
# POST carrying a live value derives active and used to drop the explicit false.
curl -sf -X POST "${DECL_PE_URL}/api/sources" \
  -H "Content-Type: application/json" \
  -d '{"id":"e2e-created-paused","type":"sensor","name":"E2E Created Paused","sensorId":"e2e.created.paused","active":false,"lastValue":[1,0],"lastUpdated":'"$(python3 -c 'import time;print(int(time.time()*1000))')"',"region":{"offset":4808,"length":2},"ttlMs":60000}' >/dev/null
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-created-paused" false "created paused with a live value"

# Reset is membership-neutral: the declared corpus set survives it untouched.
assert_machine_test_sources "$(curl -sf "${DECL_PE_URL}/api/sources")" "$expected_test_sources"
echo "RealityEngine_CPP reset validation e2e tests passed"

# Continuous expiry (RealityEngine_CI#175): the reported flag is stored AND
# validated at every read, so a lapsed TTL shows up on the next GET with no
# reset anywhere in between. Under the old behaviour this sensor kept reporting
# active until something happened to reset it.
curl -sf -X POST "${DECL_PE_URL}/api/sources" \
  -H "Content-Type: application/json" \
  -d '{"id":"e2e-continuous-sensor","type":"sensor","name":"E2E Continuous Sensor","sensorId":"e2e.continuous","region":{"offset":4804,"length":2},"ttlMs":200}' >/dev/null
curl -sf -X POST "${DECL_PE_URL}/api/sensors/e2e.continuous" \
  -H "Content-Type: application/json" \
  -d '{"values":[1,0]}' >/dev/null
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-continuous-sensor" true "fed, inside its TTL"
sleep 0.6
# No reset here — that is the whole point.
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-continuous-sensor" false "TTL lapsed, no reset"
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/state")" "e2e-continuous-sensor" false "TTL lapsed, /api/state"
# Reading did not write: a fresh value revives the source with no reset needed.
curl -sf -X POST "${DECL_PE_URL}/api/sensors/e2e.continuous" \
  -H "Content-Type: application/json" \
  -d '{"values":[0.5,0.5]}' >/dev/null
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-continuous-sensor" true "revived by a fresh reading"

# An explicitly paused source stays inactive: validation can only ever take
# activity away, never grant it. A test source with an interned sequence
# validates active, so the only thing holding it inactive is the stored flag.
curl -sf -X POST "${DECL_PE_URL}/api/sources" \
  -H "Content-Type: application/json" \
  -d '{"id":"e2e-pausable-test","type":"test","name":"E2E Pausable Test","region":{"offset":4808,"length":2},"loop":true,"inputs":[[1,0],[0,1]]}' >/dev/null
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-pausable-test" true "test source with a sequence"
curl -sf -X PATCH "${DECL_PE_URL}/api/sources/e2e-pausable-test" \
  -H "Content-Type: application/json" \
  -d '{"active":false}' >/dev/null
assert_source_active "$(curl -sf "${DECL_PE_URL}/api/sources")" "e2e-pausable-test" false "paused with its sequence intact"
echo "RealityEngine_CPP continuous expiry e2e tests passed"

# The export reports the machine as it is running (RealityEngine_CI#464). It
# carries isActive, state and wasJustMatched, and those only move on the
# spaceRuntime's copy; exporting the machine registry's reported every machine
# as freshly loaded, so cpp-1 disagreed with LSP and Scala on every machine the
# hosted lane's live MQTT traffic had advanced. Last, because it drives a
# machine and leaves it advanced.
python3 - "http://localhost:${REALITY_ENGINE_E2E_PORT}" <<'EXPORT_LIVE_PY'
import json, sys, urllib.request

base = sys.argv[1]


def call(path, body=None):
    req = urllib.request.Request(base + path, method="POST" if body is not None else "GET",
                                 data=json.dumps(body).encode() if body is not None else None,
                                 headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=60) as r:
        return json.load(r)


def first_event(machine):
    return machine["sequences"][0]["events"][0]


machines = call("/api/machines")
machines = machines.get("machines", machines)
probe = None
for m in machines:
    detail = call(f"/api/machines/{m['id']}")["machine"]
    if detail.get("perceptualMapping") and detail.get("sequences") and first_event(detail).get("elements"):
        probe = detail
        break
if probe is None:
    raise SystemExit("no running machine with a first event to drive")

inputs = [e.get("value", e) if isinstance(e, dict) else e for e in first_event(probe)["elements"]]
call(f"/api/machines/{probe['id']}/process", {"inputEvent": inputs})

running = first_event(call(f"/api/machines/{probe['id']}")["machine"])
exported = first_event(call(f"/api/machines/{probe['id']}/export")["machine"])
if not running.get("wasJustMatched"):
    raise SystemExit(f"{probe['name']}: driving its first event did not match it; the probe proves nothing")
fields = ("isActive", "state", "wasJustMatched")
diff = {f: (running.get(f), exported.get(f)) for f in fields if running.get(f) != exported.get(f)}
if diff:
    raise SystemExit(f"{probe['name']}: export disagrees with the running machine "
                     f"(running, exported): {diff}")
print(f"  export of {probe['name']!r} reports its running state")
EXPORT_LIVE_PY
echo "RealityEngine_CPP export live-state e2e test passed"

# PE POST /api/reset with optional clearAudit (SURFACE_SPEC.md; RealityEngine_CI#1025).
python3 - "$PE_URL" <<'PE_RESET_CLEAR_AUDIT_PY'
import json, sys, urllib.error, urllib.request

base = sys.argv[1]


def call(path, body=None, allow_status=(200,)):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(
        base + path,
        method="POST" if body is not None or path.startswith("/api/reset") else "GET",
        data=data,
        headers={"Content-Type": "application/json"},
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, json.load(r)
    except urllib.error.HTTPError as e:
        if e.code in allow_status:
            return e.code, json.loads(e.read().decode("utf-8") or "{}")
        raise


# Ensure both ledgers hold at least one record (refused localAI invoke always records).
call("/api/integrations/localai/invoke", {"endpoint": "/v1/models", "method": "GET"}, allow_status=(403,))
_, disp_before = call("/api/dispatch/ledger")
_, loc_before = call("/api/integrations/localai/ledger")
if not disp_before.get("records") or not loc_before.get("records"):
    raise SystemExit(f"expected populated ledgers before reset: disp={len(disp_before.get('records', []))} loc={len(loc_before.get('records', []))}")

# Plain reset preserves both ledgers and reports auditCleared=false.
_, plain = call("/api/reset", {})
if plain.get("success") is not True or plain.get("auditCleared") is not False:
    raise SystemExit(f"plain PE reset returned {plain!r}")
_, disp_plain = call("/api/dispatch/ledger")
_, loc_plain = call("/api/integrations/localai/ledger")
if len(disp_plain.get("records", [])) != len(disp_before["records"]) or len(loc_plain.get("records", [])) != len(loc_before["records"]):
    raise SystemExit("plain PE reset cleared ledgers unexpectedly")

# Query clearAudit=true empties both ledgers and reports auditCleared=true.
_, cleared = call("/api/reset?clearAudit=true")
if cleared.get("success") is not True or cleared.get("auditCleared") is not True:
    raise SystemExit(f"clearAudit query PE reset returned {cleared!r}")
if call("/api/dispatch/ledger")[1].get("records") or call("/api/integrations/localai/ledger")[1].get("records"):
    raise SystemExit("clearAudit query PE reset left ledger records behind")

# JSON body {"clearAudit": true} clears as well.
call("/api/integrations/localai/invoke", {"endpoint": "/v1/models", "method": "GET"}, allow_status=(403,))
_, body_cleared = call("/api/reset", {"clearAudit": True})
if body_cleared.get("auditCleared") is not True:
    raise SystemExit(f"clearAudit body PE reset returned {body_cleared!r}")
if call("/api/integrations/localai/ledger")[1].get("records"):
    raise SystemExit("clearAudit body PE reset left localAI ledger records behind")
print("  PE POST /api/reset clearAudit verified (query + body)")
PE_RESET_CLEAR_AUDIT_PY

echo "RealityEngine_CPP service e2e tests passed"
