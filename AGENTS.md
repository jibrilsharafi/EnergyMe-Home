# EnergyMe-Home (AGENTS.md)

Open-source residential energy monitor. ESP32-S3-N16R2 (16 MB flash, 2 MB PSRAM), Arduino 3.x via pioarduino + PlatformIO. Measures up to 16 circuits via ADE7953 (SPI) + 74HC4067 mux. Exposes web UI, REST API, MQTT (AWS IoT + local), InfluxDB, Modbus TCP.

## Highest risk: a meter that cannot be updated remotely

A meter that no longer takes updates from the cloud can only be fixed by going there. It is the worst failure of this project, worse than a crash or lost data. For any change that touches internal RAM, tasks, the MQTT client, the network or the boot:

- **The cloud update must keep working.** Its task needs one free block of internal RAM as large as its stack (`OTA_TASK_STACK_SIZE`, 8 KB). On a Home Pro what runs out is the largest free block (`ESP.getMaxAllocHeap()`), not the total free heap.
- **No failure on that path may end with only a log line.** Every cause, known or not, gets the same remedy (see `OTA_MAX_STARTS`): the meter restarts and tries again, a limited number of times, then reports the job as failed, so that it can be sent again. Do not add a special case for a single cause.
- **Nothing watches over itself.** The maintenance task restarts a meter that gets no answer from the cloud about its updates, or lacks the memory to stay connected, and the next boot first looks for an update with all the memory free. A timer that needs no free memory restarts it if that task stops.
- **The `restart` command must always work**, as the last way out from remote.
- **Test an update that really installs** on a bench meter before merging, not only the download or the build.

## Project layout

```
source/         Firmware (C++, Arduino)
  src/          Implementation
  include/      Headers + constants
  html/css/js/  Web interface (embedded in firmware at compile time)
  resources/    swagger.yaml, favicon
  lib/          Host-compilable pure logic (unit-testable)
  test/         Unity unit tests
hardware/       Schematics, datasheets
examples/       Integration configs
manual/         User-facing docs (install, troubleshoot)
```

## Build environments

- `esp32s3-dev` - debug (`-O0`), verbose logging. Use for development.
- `esp32s3-prod` - release (`-Os`), errors/warnings only. Use for releases.
- `native` - Unity unit tests, host only. Run via `pio test -e native` **from WSL** (Windows native compile is broken).

Static analysis: `pio check -e esp32s3-dev` (cppcheck + clangtidy).

## On-device logging / debugging

- **NEVER set the log `save` level to DEBUG or VERBOSE.** Saving verbose logs writes every line to LittleFS; during a memory-tight operation (an MQTT/cloud OTA download holds large mbedTLS/TLS internal-RAM buffers) this starves the heap and crashes the log task (`AdvancedLogTask`, Exception/panic). Keep `save` at WARNING or higher. (Bit us on the bench during OTA signature testing, 2026-08-13.)
- For verbose diagnostics use **UDP logs**, not flash. Use the existing `source/utils/udp_log_listener.py` — do not hand-roll a listener. `python source/utils/udp_log_listener.py -H <this-PC-ip>` configures the device destination and tails logs. Set `print` level to DEBUG (feeds UDP/serial); `save` stays WARNING+.

**Never bump the platform version** (`pioarduino 55.03.32` = Arduino Core 3.3.2 / ESP-IDF v5.5.1). v5.5.4 loses ~50 KB of internal heap and silently breaks networking under load (no crash, just unreachable). Don't change `[common]` platform / memory / flash settings - the `qio_qspi` PSRAM + `qio` flash combo is the only one that works on this SoC.

**Don't use or propose `custom_sdkconfig`** (pioarduino rebuilding the Arduino core with other ESP-IDF options). It was tried several times on this project and never worked: hard to get to build, minutes added to every build here and in CI, and a core that nobody else runs. If an option of the prebuilt core is wrong, work around it in the firmware or choose another platform version (see `openspec/changes/archive/2026-08-12-revert-platform-pin/design.md`).

## Hardware profile

`src/hardware_profile.cpp::PCB_PROFILES[]` - first entry is "latest" and the ultimate fallback. Selection: NVS `factory_ns::pcb_revision` -> matching entry. Missing/malformed -> community mode (`globalCommunityMode = true`), falls back to `PCB_PROFILES[0]`.

v6.1 (current): Y1 absent on PCB - 15 mux channels + 1 direct ADE7953 input = **16 active channels**. `MAX_CHANNEL_COUNT = 17` is the compile-time array size; always iterate using `globalHwProfile->totalChannelCount`, not the constant.

**Never hard-code GPIO pins.** Always read from `globalHwProfile`.

## Coding rules

- No `String` class - use `char[]` with named size constants + `sizeof`.
- `snprintf()` only; never `sprintf()` / `strncpy()`.
- `JsonDocument` with `SpiRamAllocator`; stream into `deserializeJson()`. No `containsKey()` (deprecated); use `is<T>()`.
- Every `while(...)` bounded by `MAX_LOOP_ITERATIONS` unless it's a task loop or already bounded by a size variable.
- No try/catch (Arduino framework). Fail-fast with early returns.
- Log via AdvancedLogger - omit module/function name (logger adds it). Levels: FATAL/ERROR/WARN/INFO/DEBUG/VERBOSE.
- Timestamps: `uint64_t` Unix seconds (`%llu`), ms only where timing matters.
- Config module pattern: `getConfiguration / setConfiguration / configurationToJson / configurationFromJson(partial)` + `_validateJsonConfiguration`. Tasks guard shared state with `SemaphoreHandle_t _configMutex`.

## FreeRTOS

- Mandatory mutex on any non-atomic shared state. Keep critical sections short - copy needed data under the mutex, release, then act on the copy.
- Graceful shutdown via task notifications (`ulTaskNotifyTake`); task self-deletes with `vTaskDelete(NULL)`.
- All task stacks are **internal RAM** (plain `xTaskCreate()`, except the maintenance task, whose static stack cannot fail for lack of memory), regardless of whether the task touches flash. PSRAM-backed task stacks were tried in the past and dropped due to problems; PSRAM is still used extensively for buffers/queues (`ps_malloc`, `SpiRamAllocator`), just not task stacks.

## Secrets / provisioning

Cloud certs and device serials live in `factory_ns` NVS partition, written at manufacturing. **Never commit secrets, certs, or device-specific config.** Devices without factory NVS boot in community mode (cloud disabled, local integrations work).

## Git

- Branch off `development`; `main` is release-only.
- Conventional Commits: `type(scope): description` - lowercase, imperative, no trailing period.
- One concern per commit. No mega-commits. Test before committing.
- **Never bump the firmware version on a feature branch** (`FIRMWARE_BUILD_VERSION_*` in `include/constants.h`). The bump is made only when a release to prod is decided, as its own `chore(constants): bump up version to X.Y.Z` commit.

## PR review before merge to `development`

Every PR gets a round of **code-review agents** and a **simplification agent** before it is merged to `development`. Not optional, not only for large changes.

- **Code review**: spawn one or more agents to review the branch diff for correctness, security, and edge cases. For anything touching auth, networking, OTA, or the request path, at least one agent's brief is adversarial (try to break it), and findings are reproduced before being accepted or dismissed - never merge on an agent's say-so alone.
- **Simplification**: spawn an agent to strip comments that restate self-evident code and apply safe structural cleanups, keeping the comments that explain non-obvious *why*. (See the `simplify` skill.)
- Triage every finding, fix or explicitly document with the reason, then re-run the applicable tests. Only then merge.

## Record the tests in OpenSpec

A pull request gets lost, OpenSpec stays with the code. Tests on a meter, measurements and failed attempts go in the OpenSpec change of that work, `openspec/changes/<name>/`, not only in the pull request. If the work has no change yet, create it.

- **`tasks.md`**: one line per test, with what was done, on which meter, and the result. Also the tests that failed or found a defect, those made with shortened times or test-only builds, and what was not tested (unchecked).
- **`design.md`**: measurements, choices, what was tried and dropped and why, known limits.
- Write each result when the test ends, not from memory at the end.
- When everything is done, move the folder to `openspec/changes/archive/<date>-<name>/`.
- The repository is public: no data from the meters of real users.

## Agent behaviour

- **Free to compile.** Run `pio run` after code edits to verify the build whenever useful, without waiting to be asked. OTA/flashing still requires explicit request, except on the two mini PC test bench meters, which the bench agent may flash, reset and test freely.
- Don't create new files (especially Markdown/docs) unless explicitly asked, OpenSpec changes excepted.
- Don't remove TODO/FIXME comments unless the underlying task is done.
- Be concise; stick to the request.
