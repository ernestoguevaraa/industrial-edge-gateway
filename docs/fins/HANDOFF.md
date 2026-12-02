# Omron FINS/UDP (MVP 4) — handoff notes

**As of 2026-12-02.** Documentation-only review; no code was changed, built or tested while
writing this file. Design and full validation record: [../MVP4_FINS_DESIGN.md](../MVP4_FINS_DESIGN.md).

## 1. Current state

Steps 1–4 of 6 are implemented: read-only FINS/UDP acquisition of DM words (Memory Area Read
`01 01`, area `0x82`), from the UDP client up to the gateway runtime and the `fins:` YAML section.
A configuration can combine OPC UA, Modbus TCP and FINS; configurations without `fins:` behave
as before. The FINS module (`gateway/{include/ieg,src,tests}/fins/`) still builds and tests on
its own without FetchContent or third-party packages (`standalone/fins/`).

Not done: step 5 (Python FINS simulator, Compose demo, process-level integration test) and
step 6 (final review for delivery, CI confirmation). **Nothing has been run against a real Omron
PLC.**

| Step | Content | State |
| --- | --- | --- |
| 1 | `FinsUdpClient`, FINS codec, standalone build | done |
| 2 | DM value decoders, retry/backoff policy | done |
| 3 | `OmronFinsSource` (`IAcquisitionSource`): read planning, polling, error handling | done |
| 4 | Runtime factory integration, `fins:` YAML, example config, RUNBOOK section | done |
| 5 | Python stdlib FINS simulator, Compose demo, process-level integration test | **open** |
| 6 | Final review, CI with pinned dependencies, release documentation | **open** |

## 2. Repository state

- Base: commit `c279b12` ("baseline"). **Everything is uncommitted** in the working tree; no
  commits, no stashes.
- Modified tracked files (14; +593/−31 lines at the end of step 4, plus documentation edits of
  this review): `CHANGELOG.md`, `README.md`, `docs/RUNBOOK.md`, `docs/references/README.md`,
  `docs/references/omron-fins/README.md`, `gateway/CMakeLists.txt`,
  `gateway/include/ieg/config/gateway_config.hpp`, `gateway/include/ieg/runtime/gateway_runtime.hpp`
  (comment only), `gateway/src/config/config_loader.cpp`, `gateway/src/runtime/gateway_runtime.cpp`
  (comment only), `gateway/src/runtime/runtime_factory.cpp`,
  `gateway/src/runtime/telemetry_mapping.{hpp,cpp}`, `gateway/tests/CMakeLists.txt`.
- New files (about 7,150 lines): `gateway/include/ieg/fins/` (6 headers),
  `gateway/src/fins/` (8 files), `gateway/src/runtime/fins_source_factory.{hpp,cpp}`,
  `gateway/tests/fins/` (10 files: 6 test programs, harness, 3 fakes),
  `gateway/tests/config/fins_config_test.cpp`, `gateway/tests/runtime/fins_runtime_test.cpp`,
  `cmake/FinsTargets.cmake`, `cmake/FinsDependencyGuard.cmake`, `standalone/fins/CMakeLists.txt`,
  `scripts/fins/{standalone-check.sh,offline-exec.sh}`, `configs/gateway.fins.example.yaml`,
  `docs/MVP4_FINS_DESIGN.md`, `docs/fins/` (this file, README, two preflight outputs, the last
  standalone-check output).
- The only behavioral change to existing code outside FINS wiring: Modbus `poll_interval_ms` /
  `timeout_ms` parsing moved into a shared helper (`parse_poll_timing`) with unchanged rules; the
  "no acquisition source" and "configuration is empty" messages now also name `fins`.
- Ignored build directories in the working tree: `build-fins/`, `build-ai-gcc-debug/`,
  `build-ai-tidy/`. The dev environment lives outside the repository in `~/ieg-dev`
  (`docs/DEV_ENVIRONMENT.md`).

Suggested commit split for review: (1) FINS codec + UDP client + standalone build (step 1),
(2) decoders + retry policy (step 2), (3) `OmronFinsSource` (step 3), (4) config + runtime
integration + example + RUNBOOK (step 4), (5) documentation (design doc, `docs/fins/`,
CHANGELOG, references). Each of (1)–(3) builds on its own; (4) needs (1)–(3).

## 3. How to reproduce the validation

```bash
# FINS module alone: no network, no third-party packages (GCC 13, CMake >= 3.25)
scripts/fins/standalone-check.sh --offline --sanitizers /tmp/fins-check/build-fins

# Full gateway (see docs/DEV_ENVIRONMENT.md; here with substitute dependency versions)
source ~/ieg-dev/env.sh
cmake -S . -B build-ai-gcc-debug -G Ninja -DCMAKE_BUILD_TYPE=Debug -DGATEWAY_WARNINGS_AS_ERRORS=ON $IEG_CMAKE_ARGS
cmake --build build-ai-gcc-debug --parallel
ctest --test-dir build-ai-gcc-debug --output-on-failure          # expected 591 tests
ctest --test-dir build-ai-gcc-debug -L fins                     # the 7 harness-based FINS tests
build-ai-gcc-debug/gateway/tests/gateway_tests --gtest_filter='Fins*'   # the 39 GoogleTest cases
```

Last recorded results (design doc §13): full suite 591/591 (GCC Debug, `-Werror`, 0 skipped),
whole-project clang-tidy and repository-wide clang-format clean, standalone check passing offline
under ASan/UBSan and TSan, 52 injected bugs detected across four mutation runs, and a manual
smoke test of the `gateway` executable against a throwaway FINS responder and Mosquitto. The
full-gateway results use the DEV_ENVIRONMENT.md substitute versions (e.g. open62541 1.4.18, paho
1.3.13), so they are strong evidence, not proof, that CI with the pinned versions is green.

## 4. Decisions already taken (design doc §8, §11–§12)

- Every nonzero FINS end code is a failed read; the full 16-bit code is kept (`native_status`,
  `fins_end_code_0xNNNN`); no warning bit is ever treated as success.
- `local_port` configurable (0 = ephemeral); a fixed port is unique per gateway.
- CJ2 defaults: 999 words per read, DM D0..D32767; lower values configurable; ranges validated
  before anything is sent.
- No end code is retried immediately unless listed (`retry.retryable_end_codes`, exact codes);
  only a timeout is retried at once by default (one retry); backoff after 3 failed cycles.
- Read blocks never include unconfigured words unless `max_gap_words` > 0; blocks are not split
  on end codes.
- `Connected` means "the PLC answered", not "a socket is open".
- Not in YAML: GCT (`0x02`), end-code masks, backoff parameters, first SID.

## 5. Remaining work

### 5.1 Step 5 — simulator and process-level tests (next)

- Python standard-library FINS/UDP simulator, following `modbus-simulator/` (package layout,
  settings, deterministic values, tests, Dockerfile): answers only `01 01` DM reads, never writes;
  deterministic faults (delay, drop, wrong SID, truncation, nonzero end code) as listed in
  `docs/references/omron-fins/TEST_VECTORS.md`.
- Compose demo (e.g. `compose.fins.yaml`) and a `configs/` file pointing at the simulator; a
  RUNBOOK demo section like §17 (MVP 2).
- Process-level integration test in `gateway_integration_tests` (skipped unless its interpreter
  variable is set, like `IEG_SIMULATOR_PYTHON`), plus `scripts/ci/check-integration-prereqs.sh`
  and the CI workflow if the simulator becomes a CI prerequisite.
- Migrate the seven harness-based FINS tests to GoogleTest (mechanical mapping in design doc §7).
  Decide whether the standalone build keeps a GoogleTest-free path.

### 5.2 Step 6 — final review for delivery

- CI with the pinned FetchContent versions: GCC/Clang × Debug/Release, sanitizer jobs,
  clang-tidy and clang-format jobs. Only GCC Debug ran the full suite locally; Clang ran the FINS
  tests only.
- Consider a CI job running `scripts/fins/standalone-check.sh` (without `--offline` if
  unprivileged user namespaces are unavailable on the runners).
- Internal documentation not yet updated for FINS: `docs/ARCHITECTURE.md` (diagram, components,
  source list), `docs/ISSUES.md` (MVP 4 backlog), the RUNBOOK title ("MVP 1–3"), a README MVP 4
  section and quick start, release notes (`RELEASE_NOTES_v0.4.0.md` or equivalent).
  `THIRD_PARTY_NOTICES.md` needs no change (no new dependency).
- Optional refactoring: one source clock interface for `ModbusTcpSource` and `OmronFinsSource`.

### 5.3 Questions for the project owner

- **MVP numbering:** README's roadmap names "metrics and observability" MVP 4, while the FINS
  documents use MVP 4 for FINS. Not resolved; README only lists FINS as "in progress
  (unreleased)".
- Open technical points (design doc §8 items 4–7): routed-network response form, node
  assignment/FINS-IP conversion mode, which end codes (if any) are transient, 32-bit word order in
  the plant's PLC programs.
- Whether more settings should be exposed in YAML (backoff, end-code masks).

### 5.4 Before production use

Verify against Omron W342/W465 and a real CJ2H/CJ2M on an authorized, segmented OT network: node
addresses, response port (`local_port`), DM capacity, register map and word order, approved
polling rate. No real PLC IPs, register maps or captures may be committed (reference notes).

## 6. Caveats and process notes

- Test fakes, not hardware: the UDP tests use in-process fake PLCs on 127.0.0.1; behavior under
  real packet loss, reordering or routed FINS networks is untested.
- Known limitations by design: IPv4 only; one outstanding request per device; a late answer
  delayed across 255 later requests could match a reused SID (design doc §3).
- The mutation-test scripts and the smoke-test responder were throwaway files outside the
  repository; only their results are recorded (design doc §13). During step 2, one mutation run
  was interrupted by a tool time limit and left one injected change in `retry_policy.cpp`; it was
  detected and restored, every mutation site was verified original afterwards, and later runs
  used an on-disk backup with automatic restore.
- `docs/fins/README.md` explains the sandbox restrictions (preflight outputs) and why the second
  preflight still shows WARNs for tools the dev environment provides.
