# RealityEngine_CPP Guidance

Last reviewed: 2026-11-04

See `/Users/johnt/workspace/GitHub/CLAUDE.md` for the integrated application map. Update both this file and the root map when C++ engine ownership, startup behavior, API parity, or PE integration changes.

## Role

This repo contains the C++20 Reality Engine and Perception Engine implementations. It participates as `cpp-1` in multi-engine runs and is a primary parity target against LSP and Scala.

## Codebase Map

- `src/reality_engine_server.cpp`: RE HTTP server entrypoint.
- `src/perception_engine_server.cpp`: PE HTTP server entrypoint.
- `src/reality.cpp`: machine loading and core runtime behavior.
- `src/http.cpp`: HTTP routing/support.
- `src/mqtt_bridge.cpp`, `src/mqtt_client.cpp`, `src/mqtt_mapping.cpp`: MQTT integration.
- `src/sta_checker.cpp`: state/temporal analysis support.
- `include/reality/`: public headers.
- `config/`: runtime defaults and integration config.
- `tests/`: unit, integration, and e2e coverage.
- `docs/openapi/`: generated API documentation.
- `scripts/`: support utilities (`smoke-test.sh`).

## Runtime snapshots (RealityEngine_CI#287)

`src/snapshot.cpp` keeps, for every retained step (`historyLimit`), the active list after it,
its held output cells, its contributions and its clock, whether or not K-line capture is on, and serves
`POST /api/runtime/snapshot`, `GET /api/runtime/snapshots`,
`GET`/`DELETE /api/runtime/snapshot/:id` and `POST /api/runtime/restore`
(SURFACE_SPEC "K-lines and runtime snapshots"). A body is `re-snapshot/1`, its id
the hex of its digest (JCS without the clocks' instance and lamport), so the same
state has the same id on every runtime. Restore re-establishes the held output cells (`heldAfter`, #1108), the controls, the
overrides and `activeAfter`; a corpus scope also replaces the history and the
step count. A restore is a reset for K-line capture. `RE_SNAPSHOT_STORE` is
`memory` (default), `file:<dir>`, `qdrant:<https url>` or `off` (503 on all six).
`POST /api/runtime/snapshots/nearest {isre, limit}` ranks the stored snapshots
by the sparse dot product of their state (the ISRE at `span.to`), summed in
ascending cell order, the same on every store.

The Qdrant store (RealityEngine_CI#900) calls Qdrant through `http::request_json` (the RE stamps no outbound clock):
- **https only.** An `http:` URL leaves the store off, with the reason in the log.
  With the lane on, it presents the lane certificate.
- **Collection:** `RE_SNAPSHOT_COLLECTION` (default `re-snapshots`), sparse vector
  `isre`, created on first use.
- **Point:** id from sha256(`INSTANCE_UUID:<id>`), payload `body` = the JCS bytes.
  Every read filters on `instance`.
- **Failure:** Qdrant down or refusing is 503 on that request, never a boot
  failure.

## Latched and single-shot outputs (RealityEngine_CI#1028 part 2)

SURFACE_SPEC 1.6.3 "Latched and single-shot outputs". The loader reads
`latchedOutput` on the machine, CES and event (`Machine::output_latched`,
nearest wins, default single-shot). `apply_output_latches` in `run_phases`
keeps `heldOutputs` per (machineId, region offset): a region a machine does not
present into gets a `hold` merge entry when it holds a latched cell, and its
unlatched cells are committed `-1` when no entry writes them. The arbiter reads
`-1` as abstaining; the RE's ISRE and the PE's assembly read it as `0`. Reset
clears the held cells; a snapshot keeps them (`heldAfter`, `held_snapshot`) and a
restore re-instantiates them (`restore_held`; SURFACE_SPEC 1.6.5,
RealityEngine_CI#1108). `verify_latched_outputs` covers it.

## Building

**Builds are controlled through `RealityEngine_CI`, not from here.** This repo is
an independent git repository, not a subproject of CI or of any other engine.
Read the contract before building or deploying:

    RealityEngine_CI/docs/BUILD_CONTROL_CONTRACT.md

```bash
cd ../RealityEngine_CI && ./scripts/regression-test.sh --execute --build-only
```

The per-repo commands below are for working on this repository alone — never as
the last step before a parity claim, which the provenance gate will refuse
anyway if the artifact does not match the source.

## Key Commands

```bash
make all
make test
make e2e
make e2e-services
make e2e-healthkit-spezi
./start.sh
./stop.sh
```

Use `make all`, not `make build`.

`.github/workflows/gcc-build.yml` runs `make all` and `make test` on GCC
(ubuntu) for every PR. clang on macOS accepts code GCC rejects (#159/#160), and
the CI regression lane builds with GCC. It is the minimal peripheral lane the CI
engineering contract allows: a compile and unit-test gate, never verification.

## Runtime Contract

- The machine corpus should usually load from `../RealityEngine_Machines/machines`.
- Startup, corpus loading, and PE source state are common causes of parity drift.
- **Machine ingestion and PE source membership** are governed by the canonical
  contract, not by this file. See "## Machine ingestion" below.
- Keep `/api/machines`, `/api/engine/active`, `/api/perceive`, `/api/pe/*`, K2 A2A routes (`docs/A2A_FRAMEWORK.md`), and MQTT behavior aligned with LSP and Scala.
- OpenClaw/ACP environment defaults should match the root application map.
- **Lane TLS** (RealityEngine_CI#668, this repo's #193). With `RE_TLS_CERT` set,
  the RE and PE serve TLS 1.3 with mTLS on their own ports, and call internal
  peers over `https` with the lane CA and their own certificate. With it unset,
  nothing changes. The contract, including which peers count as internal and
  which PE routes are open to devices, is `RealityEngine_CI/docs/TRANSPORT_SECURITY.md`.
  The code is `src/http.cpp`; `tests/http_tls_tests.cpp` pins it.

## Machine ingestion

Governed by the canonical contract, which lives in `RealityEngine_CI` and
nowhere else:

    RealityEngine_CI/SURFACE_SPEC.md  §  Machine ingestion

Do not restate it here. It defines what ingesting a machine interns, how
`PE_SOURCE_BOOTSTRAP` gates it, and how those sources compose `ISRESeed(n)` —
and it governs this repository's implementation of all three.

Implemented in `perception_engine_server.cpp`: `source_bootstrap_env` parses the
flag, `bootstrap_test_sources_from_reality` interns at boot. Note #40 asked for
the opposite default and was implemented before #46 inverted it — the flag
handling and the read-path removal from #40 both stand; only the default moved.

## Editor tooling

Use `clangd` for C++20. The Makefile is the build source of truth. Generate `compile_commands.json` only when needed for navigation, and keep generated files uncommitted unless requested.

## Editing Rules

- Inspect `start.sh`, `src/reality_engine_server.cpp`, `src/reality.cpp`, and `src/perception_engine_server.cpp` together for startup issues.
- Run `make test` for local logic changes and `make e2e` for corpus/API changes.
- Do not commit binaries, logs, generated reports, or runtime state.

## Step completion point (RealityEngine_CI#375)

A step composes in parallel and resolves atomically: every machine's composition
runs as a `std::future` on the domain worker pool, `run_phases` joins every one
(`futures[i].get()`) before resolution, and OSRE(n) is committed once. The
committed (ISRE, OSRE) pair is published through `PerceptualSpaceRuntime::onStepCommitted`
to the server, which records `completedStep` and `notify_all`s a
`std::condition_variable` under `spaceRuntimeMutex` (the lock every step runs
under). `GET /api/engine/steps/:n/pair?timeoutMs=` waits on it with `wait_for`,
which releases the lock while waiting. The two history routes read under the same
lock. Steps are numbered from 0.

## Arbitration retention and the instance clock (RealityEngine_CI#296)

`onStepCommitted` also ticks the instance's Lamport clock and, with
`arbitrationRetention` on, keeps the step's records (`last_arbitration()`) in
`arbitrationSteps` under its step number and Lamport value, before the
completion is published. A reset (-1) drops them; the clock keeps its value.
`GET /api/arbitration` answers the legacy object while retention is off (its
bytes unchanged) and the window's steps as a list while it is on (`?step=N`
reads one; 404/410/409/400), records by cell and contributions by
`(provider, originId, cesId, outputVectorId)`. Controls `arbitrationRetention`
(default `false`) and `arbitrationWindow` (default 1, max 1024).

The clock is `{instance, lamport, step}` (`GET /api/engine/clock`,
`InstanceClock` in `src/instance_clock.cpp`). A UUID belongs to an **instance**,
never an engine type or image: CI allocates it (`INSTANCE_UUID`); without one
the server mints a v7 UUID at boot. `lamport` ticks once per committed step and
never resets. An allocated instance keeps `<uuid>.lamport` in
`INSTANCE_CLOCK_DIR` (default `~/.reality-engine/clock/`) — a high-water mark
reserved 1024 ahead, written (temp + rename) before any tick past it — and holds
`lockf` on `<uuid>.lock` for its life, so a second live process with the same
UUID refuses to start. An unreadable or unwritable clock refuses the start too.

K-lines (RealityEngine_CI#603, #178) are captured in `src/kline.cpp`
(`include/reality/kline.hpp`) at the step completion point, beside arbitration
retention: the tracker observes each committed step's sequence results and the
running machines' active events, never re-deriving the transition rule, and
appends closed K-lines (`re-kline/4`: `/3` plus `heldBefore`, the held output regions before the K-line opened, RealityEngine_CI#1134; SURFACE_SPEC "Windows" phase 1 and its
"Readings that pin the rules", RealityEngine_CI#911) and `sustain-end` events to the instance's
store, `<INSTANCE_KLINE_DIR>/<uuid>/` (default the clock dir's sibling
`klines/`), fsynced before the completion is published, with the open table
checkpointed in `open.json`. A minted UUID keeps K-lines in memory only. The
controls `klineCapture` (default `false` until the PE half lands; owner,
2026-11-26), `klineFeedbackHops`, `klineMaxSpan` (default 256, in [1, 65536],
applied at open), the phase 2 flow-window controls `klineFlowCapture` (default
`false`) and `klineQuietSteps` (default 3, in [1, 1024]), and `klineStoreMaxBytes` are on
`/api/engine/config`, as on LSP and Scala; `RE_KLINE_CAPTURE=1` sets capture's
initial value. Turning capture off leaves the store untouched; turning it on
closes what the checkpoint holds first. The routes (`/api/klines`, `/open`,
`/stats`, `/:id`, `POST /export`) are in `docs/openapi/reality-engine.yaml`.
`bin/kline_tests` covers the boundaries and the store, and each window rule:
the interest histogram, a loop and re-entry into an initial event, an `entry`
after capture starts mid-drive (`set_baseline`, also called after a restore),
`windowed` and its continuation, splices (RealityEngine_CI#1103: RS1 -> RS2
and back, each a new `kind: "splice"` record naming the machine change, between
two CESs of one machine and across domains; nothing closes `fed-back`), a
self-feeding run, CES disjointness, and flow windows: a `quiescent` flow K-line
with and without an episode, and a `windowed` one with its continuation. The
loader refuses a machine whose CESs are not disjoint (`NotDisjoint`): boot
logs and skips it, and the POST routes answer 422.

The PE half (`src/isre.cpp`, `include/reality/isre.hpp`) records one
`re-isre-composition/1` per completed push into `<INSTANCE_ISRE_DIR>/<pe_uuid>/`
(the K-line store's format, keyed by the RE's commit): each input cell's winner
from the same assembly the push sent (`PerceptionEngine::composition()`), named
under `re-source-kinds/2` read from `<MACHINES_DIR>/../schemas/source-kinds/`;
the fold's `kept: osre` and unwritten OSRE cells are `feedback`. A source's
`causedBy` is the `RE-Clock` its last write presented (`currentRequestClock`,
set by `participant_clock.hpp`). `isreCapture` (default `false`) and
`isreStoreMaxBytes` are on `PATCH /api/config`; `RE_ISRE_CAPTURE=1` sets the
initial value, and with it on a missing taxonomy refuses the boot. Routes:
`GET /api/isre-composition`, `/stats`, `POST /export`. `bin/isre_tests`.

## Standing rules

The standing rules are in
`../RealityEngine_CI/docs/ENGINEERING_CONTRACT.md`, which is
authoritative. They are not listed or summarised here, so this file never
falls behind the contract. Read it before changing anything here.

## V0.0.4 shared-PE Source retirement

`PATCH /api/sources/:id` accepts the guarded `reconcileExpired` snapshot extension. It retires only an expired, unchanged sensor region under the native state lock, with a late-reply cache fence. Foreign Source overlap, sensor aliases and current OSRE ownership are refused; global PE state and historical samples are retained. The integration and qualification contract belongs to RealityEngine_CI. This does not provide per-principal Source authorization or domain admission.
