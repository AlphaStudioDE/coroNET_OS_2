# coroNET 2 reliability audit for 1.0.1

This report covers the changes since 1.0.0, based on `fec4740`. It includes
local verification of the release sources, not a physical installation. See
the [release notes](../../UPDATES.md#101) and the [previous audit](../2026-10-29/FIXES.md).

This review followed state and commands across the printer, ESP32 services,
touchscreen, web UI and Android client. It also checked the release workflow and
hardware archives. Host tests exercise selected production paths with substitute
clocks, storage, buses and transports. They do not prove every interleaving or
qualify the device for unattended operation.

## Findings and changes

| Area | Finding and correction |
| --- | --- |
| Moonraker | Four ArduinoJson lookups using a `nullptr` default ignored the strings present in WebSocket deltas. Explicit string extraction restores state, filename, active tool and material updates without waiting for HTTP. Cancellation maps to Idle, not a print fault or a successful finish. |
| Telemetry | HTTP failures no longer replay a successful cached snapshot. Data retains the worker timestamp. Silent full subscriptions fall back to polling after 5 s; explicit disconnects invalidate data. Missing delta fields keep a value, while explicit invalid readings clear it. Replaced spool lists clear old entries. |
| Temperature | A fresh printer event cannot refresh an old chamber sample. Controlled Panda heat checks both printer freshness (10 s) and the separate chamber limit (65 s, allowing two normal 30 s HTTP audits). Ventilation also checks chamber age. |
| Panda Breath | Automatic tempering requires a successful print. Interrupted ramps retain their timer. Drying has a local deadline; unrelated edits no longer restart it. Reconnect uses remaining hours rounded up. Commands recheck state before activation, stop on a failed prerequisite and retry after backoff. At cycle end the integration remains available for STOP retries until both writes succeed. A newer settings revision wins. |
| Restart | The manual GPIO 46 HIGH request is cleared. Enabled one-shot preheat, tempering and drying modes return to OFF so the unit can request shutdown instead of restarting the whole timer. Automatic and forced hold retain their existing semantics. No NVS layout change. See [hardware notes](../../HARDWARE.md). |
| Ventilation | Concurrent updates are serialized. Small final fan/servo steps are no longer skipped. The UI reports the last accepted PWM command, not the failed target. A failed write is retried. This is not a position or speed sensor. |
| LED | Calibration cannot indefinitely take over after a client vanishes. It expires after five minutes without a calibration start/color selection or yields to a preview. Physical color processing runs outside the frame lock; a complete preview is copied under lock. Android's fallback now uses the same labels and indices as the firmware. |
| Boot, sound, touch | A long boot WAV no longer blocks the UI and network after the 35 s full sequence. A printer wakeup is not a touch that silences sound. A failed repeat cannot inherit the prior natural end. Remote saver changes and touch during timeout evaluation are handled. |
| Web and Android | Web writes are ordered and reconciled so old polls, late previews and failed readback cannot undo newer intent. Android groups commands by device lifetime, serializes writes, moves blocking I/O off Main and avoids matching unrelated devices by empty addresses. Pairing is not discarded when a new challenge is cancelled. |
| Connectivity and updates | Local name registration can retry after rapid reconnect. Update and reset requests share an exclusive slot. Boot validation does not erase a concurrent check result. Incomplete writes are aborted. Release validation requires an exact boot version, not a substring found elsewhere in the image. |

## Local evidence

See [test commands](../../../tests/README.md). Results below are from Windows, not a remote CI run.

| Check | Result |
| --- | --- |
| ESP32-S3 PlatformIO build | Passed. Static RAM 70,540 / 327,680 bytes (21.5%); program 2,665,750 / 6,291,456 bytes (42.4%). These are link-time figures, not free DMA or heap measurements. |
| Firmware image and package | 2,666,176-byte DIO application in the local build. Exact `1.0.1` boot marker, ESP32-S3 ID, application descriptor and Espressif validation hash checked. Verified the partition layout, package checksums, merged images at 0x0, 0x8000, 0xE000 and 0x10000 and equality with the standalone firmware. |
| Runtime | 31 groups passed. Includes 48 startup combinations (two schemas, six modes, enabled/disabled, default/custom calibration), real ArduinoJson deltas, time wrap, partial commands, lost telemetry during activation, pending STOP, restart and update coordination. |
| Display and web | 6 display-transfer checks and 5 web scenarios passed, including DMA timeouts and deliberately reordered responses. |
| LED | 55,698 host frames, both startup timelines, 336 NEW and 336 LEGACY selections in normal and mirrored layouts, preview expiry, eight calibration colors and buffer guards. Catalog names and order match Android and the documentation. Not a measurement of frame pacing or color on a strip. |
| Android | Debug APK assembled. 20 JVM tests passed (13 BLE, 5 Wi-Fi/model, 2 LED protocol). Lint: 0 errors; 9 dependency notices and one portrait-lock warning. AGP 8.7.2 reports compile SDK 36 above its tested range. No toolchain or orientation upgrade in this patch. |
| Static and archive checks | Cppcheck performance/portability pass with target configuration; no outstanding diagnostics in those categories. The extended pass excluded the two large renderer units covered by the frame runner. Four hardware ZIPs and one 3MF were readable. All 57 binary STLs had consistent header counts and byte lengths (349,880 triangles). No mechanical fit or airflow claim. |

## Update and recovery checks

- Simulating a 200 ms delay before the first firmware byte reproduced a false
  rejection. The updater now allows up to 5 s for that byte without consuming
  it. A wrong first byte is still rejected immediately. Prerelease comparison
  sorts numeric components numerically.
- The release validator checks the ESP32-S3 chip ID and the application
  descriptor. It rejected a real merged factory image that previously passed
  the application header checks, and rejected a build with a version suffix
  when the expected version was the corresponding stable release.
- The SD tests exercise mount failure, invalid images, interrupted writes,
  failure recovery and retry. See the [SD procedure](../../../FLASHING.md#offline-sd-recovery).
  No physical update or interruption was performed.

## Physical release gates

1. **Start with heat sources isolated.** Use simulated telemetry, a test endpoint and a passive output indicator. Check manual HIGH, restart, preheat, successful finish, cancellation, stale chamber data, partial STOP and reconnect after a deadline. Verify the actual external device separately under supervision. Socket writes are not actuator acknowledgements; while disconnected, coroNET cannot enforce a physical shutdown.
2. **Printer and ventilation.** Exercise Error to Printing, pause, cancellation, tool changes and Wi-Fi loss during a job. Compare the display, Android and web views. Confirm actual fan duty, flap travel, end stops and recovery on the assembled hardware.
3. **Simultaneous load.** Run long and quick boots with audio, switch NEW/LEGACY rapidly from all three interfaces, leave calibration open, wake by touch and change devices during pending commands. Measure frame pacing, I2S artifacts, LCD timing, watchdog resets, task stack margins and the largest free internal/DMA block over a long run.
4. **Recovery.** On a dedicated test unit only, verify update checks, a failed transfer, recovery from SD, reboot validation and rollback. Preserve a recovery image. Confirm the new version on the board, in the web UI and on Android before any public release.
