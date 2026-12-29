# AGENTS.md

The development standards for this repository are in
[`CONTRIBUTING.md`](CONTRIBUTING.md), with the detailed C++ and code-structure rules in
[`docs/cpp-style.md`](docs/cpp-style.md). **Read `CONTRIBUTING.md` before changing anything.** It is
the single source of truth; this file only points at it and repeats the few rules that cause the
most damage when missed.

- Build with `make build` or `./build.sh -b`; the target comes from `build_board` in the
  git-ignored `platformio.local.ini`. `-f` is upload-filesystem, not flash.
- `make atari-lwm` (or `./build.sh -p ATARI`) runs the host build and the only automated tests
  there are. Use it before proposing a change.
- Never hand-edit `platformio-generated.ini`, `platformio.ini`,
  `platformio-ini-files/platformio.common.ini`, `managed_components/` or `data/BUILD_*/`. They are
  generated.
- `sdkconfig.*` and `include/version.h` are listed in `.gitignore` but tracked, and builds rewrite
  `sdkconfig.<env>`. Check `git diff --stat` and never commit incidental sdkconfig churn.
- Never use a bare `bool` for success or failure, returned or stored — use `success_is_true` /
  `error_is_true` from `include/global_types.h` and test with `.is_success()` / `.is_error()`,
  with no comment restating what the result means.
  Compare a `fujiError_t` against `FUJI_ERROR::NONE`, never `FUJI_ERROR::UNSPECIFIED`.
- Use the `u16le_t` / `u24be_t` family for wire data instead of bit shifts or `htole*()`.
- Extend the shared `fujiDevice` / `NDevice` bases by overriding a virtual. A macro the check
  doesn't allow in a preprocessor conditional under those directories fails a test, as does
  `SYSTEM_BUS` under `lib/media/`.
- Keep comments short, keep one concern per pull request, and re-read the comments in your diff
  before committing to confirm the change did not make them untrue.
- A new source directory gets a `README.md` in the shape CONTRIBUTING describes. It says what the
  directory is for and what the code can't show; it doesn't list files or overridden methods.
- Keep the pull request description short: why the change exists and what to look at. Do not
  restate the diff file by file, paste build logs, narrate the work, or pad a section to look
  complete — leave a section out instead. `.github/PULL_REQUEST_TEMPLATE.md` is a prompt sheet,
  not a form.

@CONTRIBUTING.md
@docs/cpp-style.md

## Experimental Fuji services (personal fork)

This section applies to the fuji-development branch of the personal firmware fork. Preserve the upstream development standards above. Fuji is a separate native-compiled language project; this fork experiments with optional peripheral services. The companion sibling checkout `../fujinet-qhandler` contains the design specification, development context and development log. If available, read its AGENTS.md and relevant docs before new Fuji service work; do not copy private project documents or secrets into this public fork.

- Keep additions portable between FujiNet-PC and ESP-IDF builds; favor isolated service libraries, existing filesystem/device/bus abstractions and upstream conventions. Keep vendored dependencies pinned and modifications limited. Don't edit generated configuration.
- Current proof of concept: embedded SQLite on the PC target, a thin database wrapper and startup smoke test. Treat it as experimental. Review and make the test opt-in/configurable, add focused tests, and verify normal Atari operation before extending it. ESP32 SQLite operation and memory footprint remain unverified.
- Next investigations: SD-backed SQLite VFS/locking/durability, internal heap versus PSRAM and flash measurements, bounded asynchronous query execution and result handles. Direct query and programmable execution services are design candidates, not available devices. Embedded Ruby and a small query library are later feasibility work.
- Keep database work away from SIO timing-sensitive paths and interrupts. Prefer bounded queues, worker-owned connections, explicit cleanup, stable errors and measured resource budgets. Investigate existing device IDs and notification mechanisms before introducing new commands. Avoid unauthenticated remote execution or unrestricted database/file access.
- Use the PC build/test path first and compile the selected ESP32 target before claiming hardware portability. Record exact commands, results and limitations; don't flash or upload filesystem images without explicit permission.
- Work only in the authorized personal fork; never push to or open a pull request against the upstream project unless specifically authorized. Do not commit/push or change external project tickets without explicit permission. Review the diff and preserve unrelated user changes.
- Update the companion project's development log after substantial work when available; keep private context there instead of adding it to this public repository. Ask for clarification if design documents or the intended target are missing.
