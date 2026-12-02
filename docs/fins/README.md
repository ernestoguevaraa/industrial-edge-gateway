# FINS/UDP work — sandbox restrictions record

Raw, unmodified output of `scripts/alignerr-preflight.sh` (read-only, offline inventory):

| File | When |
| --- | --- |
| [preflight-baseline.txt](preflight-baseline.txt) | First command of the task, before anything was installed or changed |
| [preflight-with-dev-env.txt](preflight-with-dev-env.txt) | After `docs/DEV_ENVIRONMENT.md` setup, with `~/ieg-dev/env.sh` sourced |

Final run of `scripts/fins/standalone-check.sh --offline --sanitizers` (no network, temporary
build path shortened to `<tmp>`, CTest progress lines omitted):
[standalone-check-output.txt](standalone-check-output.txt).

## Restrictions in effect (baseline) and how the work dealt with them

| Restriction (preflight line) | Effect | Handling |
| --- | --- | --- |
| GCC 13.3, CMake 3.28.3, Python 3.12.3 present; C++20 `-Werror` probe PASS | Standalone prerequisites met | FINS module builds with only these |
| `clang++`, `clang-format`, `clang-tidy`, `docker` missing | No Clang build, no format/tidy, no Compose | Clang 18 / clang-format-18 / clang-tidy-18 obtained through DEV_ENVIRONMENT.md (user space, `~/ieg-dev`); Docker remains unavailable |
| mbedTLS, libmodbus, SQLite3 headers/libraries missing | Full gateway cannot configure with system packages | Unpacked into `~/ieg-dev/sysroot` by DEV_ENVIRONMENT.md |
| Main CMake uses remote FetchContent URLs | Full configure fails offline | FINS has its own standalone project without FetchContent; the full build used DEV_ENVIRONMENT.md's local-source override |
| UDP loopback on 127.0.0.1 works | Real-socket tests possible | Client tests use a real in-process UDP peer |
| No root, no `sudo` | No `apt install` | Nothing installed system-wide |

Network, as observed during the task (not part of the preflight): `github.com` did not resolve,
while `archive.ubuntu.com`, `deb.debian.org` and `pypi.org` were reachable. That is exactly the
situation DEV_ENVIRONMENT.md was written for, so its setup script ran unchanged and succeeded. The
standalone FINS build was nevertheless verified with **no** network at all
(`scripts/fins/standalone-check.sh --offline`: a network namespace with only loopback).

The second preflight shows only `clang++` turning to PASS. It still reports the other tools and
libraries as missing because it probes the unversioned names `clang-format`/`clang-tidy` and the
compiler's default search paths; the dev environment provides `clang-format-18`,
`clang-tidy-18` and the libraries under `~/ieg-dev/sysroot`, passed to CMake through
`$IEG_CMAKE_ARGS`. Those WARNs therefore do not mean the full build was impossible.

Design, tests and the validation record: [../MVP4_FINS_DESIGN.md](../MVP4_FINS_DESIGN.md).
Current state, remaining work and handoff notes: [HANDOFF.md](HANDOFF.md).
