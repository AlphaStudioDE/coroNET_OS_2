# coroNET OS 2 Roadmap

This roadmap describes direction, not a promise of release dates. Features move to complete only after they build successfully and are validated on the target hardware. Release `0.5.0` closed the planned visual and interaction refinement pass across the complete firmware, Android companion, and browser panel. Release `0.6.0` completed the detailed coroNET OS 1 parity and reliability audit. Releases `0.6.1` through `0.6.9` completed the physical-validation correction line with a hardened OTA-to-runtime handoff, supervised BLE startup, restored Wi-Fi/BLE coexistence defaults, direct portal discovery, safe browser-state serialization, persistent boot-crash evidence, an ordered startup-memory handoff before the first HTTP request, core OTA validation before independent network clients, and protected stack headroom for Moonraker failure and recovery handling. Release `0.7.0` began the dedicated stability-test phase for the reference unit and external testers; `0.7.1` applies the first tester-led correction by restoring coroNET OS 1's durable `OTHER` selection and keeping Color Remix previews aligned across all interfaces. Development remains focused on endurance, recovery, reproducible defect correction, and formal 1.0 qualification.

## 1.0.1 Reliability Update

- [x] Correct live printer deltas, fallback polling and expired temperature handling.
- [x] Improve PWM retries, one-shot heater shutdown, LED previews, audio and wake behavior.
- [x] Coordinate browser and Android changes, align the offline catalog and exercise update failures.
- [ ] Complete the [physical checks](docs/audits/post-1.0.0/README.md#physical-release-gates) for recovery, radio coexistence, heater behavior and sustained load.

## 1.0.0 Cancellation Correction

- [x] Map cancelled/canceled jobs to Idle without masking actual error/timeout states.
- [x] Add production-source status normalization regression coverage.
- [x] Align firmware and companion version metadata with 1.0.0.
- [ ] Confirm cancel -> Idle -> new print on physical printer hardware.

## 0.9.9 Audit Correction Milestone

- [x] Implement corrections for the 17 confirmed firmware, web and Android audit findings.
- [x] Add production-source regression tests for WAV/audio, chamber telemetry, Panda/OTA, display transfers, web races and BLE framing/settings.
- [x] Build coordinated firmware, embedded web panel and Android version 0.9.9.
- [ ] Qualify 0.9.9 on physical hardware under simultaneous LED/audio/UI/network load.
- [ ] Measure the new optional Panda worker stack margin and runtime free/largest DMA.
- [ ] Complete real BLE fault/reconnect and OTA interruption/recovery qualification.

The latest release is **1.0.1**. The milestone history above describes earlier
releases; successful code/build tests do not mark these physical checks complete.

## Foundation

- [x] MIT-licensed PlatformIO repository
- [x] custom JC3248W535 board definition
- [x] local display and touch BSP
- [x] PSRAM-first allocation policy
- [x] LVGL canvas in PSRAM with bounded DMA transfer buffers
- [x] versioned NVS settings, migrations, revision tracking, and debounced persistence
- [x] unique hardware-derived device identity
- [x] secured NimBLE peripheral and authenticated local WiFi API
- [x] Moonraker WebSocket telemetry with HTTP fallback and integrity audits
- [x] automated GitHub firmware build
- [x] harden BLE framing, command queue, and exact JSON parsing
- [x] secure and pair the local WiFi control API
- [x] add WiFi-to-BLE recovery fallback
- [x] finalize flash partitions before the first public firmware image

## User Experience

- [x] first-run setup wizard
- [x] validated WiFi setup with nearby network selection and connection feedback
- [x] automatic Snapmaker and Moonraker discovery during first setup
- [x] modern home dashboard with live printer, progress, temperature, and connectivity state
- [x] one-screen-at-a-time navigation and complete live Settings controls
- [x] LED, ventilation, and sound tabs
- [x] Coronet, Graphite, Aurora, and Minimal UI skins
- [x] dark and light mode for every skin
- [x] revisioned settings with immediate service application and debounced NVS persistence
- [x] physical pairing reset/confirmation screen
- [x] seven clock styles, screen saver, display-off mode, and printer-error wake
- [ ] accessibility, localization, and touch calibration review

## Companion App

- [x] Android project for OS 2
- [x] discover and remember multiple coroNET devices
- [x] BLE setup, secure token pairing, and fallback connection
- [x] preferred local WiFi control
- [x] bidirectional state and settings synchronization
- [x] printer error and finish notifications
- [x] automatic reconnect, revisioned conflict resolution, and per-device offline cached state
- [x] true 2 FPS LED output preview over WiFi and BLE

## Hardware Services

- [x] SD card service, bounded WAV index, and asset validation
- [x] modern I2S output driver with PSRAM staging and measured DMA profiles
- [x] non-blocking I2S WAV audio engine
- [x] layered RGBW LED engine
- [x] logical right, center, left, and inside mapping
- [x] ambient, dimming, mirroring, and previews
- [x] full first-run and short daily boot experiences with synchronized screen, LED, audio, and live-state handoff
- [x] printer-aware LED layers and rebuilt OS 1 animation concepts
- [x] PWM fan control
- [x] servo flap control and calibration
- [x] ventilation logic driven exclusively by printer telemetry, with failsafe states
- [ ] Panda Breath discovery and direct control validated on physical hardware
- [x] improved Panda automatic, preheat, tempering, forced-on, and drying state machine

## Connectivity And Updates

- [x] non-blocking printer polling worker with consecutive-failure tolerance
- [x] non-blocking mDNS and local-subnet printer discovery
- [x] resilient printer connection lifecycle and reconnect telemetry
- [x] shared revisioned printer telemetry and transition contract
- [x] event-driven Moonraker WebSocket updates with HTTP integrity fallback
- [x] OTA update service with rollback validity marker
- [x] SD recovery update path
- [x] validated factory Flash Download Tool package
- [x] versioned release metadata, checksums, and changelog

## Future Integration Spotlight: AirGuard 300

**AirGuard 300** is a separate open-source DIY chamber-heating project being developed in parallel by Damian Borkowski. It is intended for broad Klipper compatibility and is being engineered around an uncompromising safety-first architecture, with the ambition of becoming the safest DIY chamber-heating platform in its class.

coroNET OS 2 is planned to become its native visual and control companion. The integration direction includes:

- [ ] automatic AirGuard 300 discovery on the local network
- [ ] authenticated status, telemetry, and command exchange
- [ ] clear presentation of heater state, chamber targets, safety interlocks, and faults
- [ ] coordinated ventilation and chamber-heating behavior without bypassing AirGuard's independent safety layers
- [ ] matching controls on the coroNET touchscreen and Android companion app
- [ ] public protocol documentation so both projects remain open and independently buildable

The protocol, hardware details, and release schedule will be published only after the relevant safety mechanisms have been validated. Until then, AirGuard 300 remains a deliberate glimpse of the wider open-source ecosystem planned around coroNET.

## Chitu Systems Snapmaker U1 Enclosure Integration

coroNET 2 is being prepared for a documented integration with the [Chitu Systems Snapmaker U1 Top Cover & Enclosure](https://www.chitusystems.com/collections/chitu-systems-new-arrivals/products/snapmaker-u1-top-cover-enclosure?variant=48364859654380). The side opening provides a natural location for the coroNET-controlled fan and servo iris/flap, while the rear pass-through can carry a chamber-heater cable without cutting the cover.

- [x] document the functional boundary between the passive enclosure and coroNET's active control layer
- [x] map the existing PWM fan, servo iris/flap, temperature-target, fail-safe, Panda Breath, and DIY-heater workflows to the enclosure use case
- [x] preserve and attribute the manufacturer's product images with a direct store link
- [ ] validate coroNET frame, status lighting, touchscreen placement, and cable clearance with the Chitu enclosure installed
- [ ] measure the side opening and publish non-destructive fan, iris, and duct adapters
- [ ] validate airflow direction, fan range, servo limits, heater-cable routing, strain relief, and emergency fail-safe behavior on physical hardware
- [ ] characterize chamber behavior with the enclosure open, passively closed, heated, and actively ventilated for representative filament groups
- [ ] document suitable external exhaust and filtration arrangements without making unverified filtration or emission-removal claims
- [ ] publish installation photographs, measured drawings, printable adapter files, and final assembly instructions

## Release Path

### 0.3.3 - Software Audit Baseline

- [x] complete cross-project audit of firmware, Android companion, and browser panel
- [x] validate the complete 336-animation LED catalog against names, enums, render cases, and documentation
- [x] make remote settings updates transactional across BLE and WiFi
- [x] harden Android network handling, permission feedback, and pairing-token storage
- [x] add Android unit tests and run firmware, Android, and LED validation in CI
- [x] publish matching OTA firmware, Flash Tool package, checksums, and Android APK

### 0.4.x - Physical Refinement And Corrections

- [x] publish the first coordinated `0.4.2` physical-validation build for firmware, Android, and browser control
- [x] add firmware-driven 2 FPS LED previews to Android and the browser without additional DMA allocation
- [x] add local two-hour temperature history with per-series controls and active-tool emphasis
- [x] redesign the Android companion for portrait phones and make discovery scale to multiple coroNET devices
- [x] harden rapid sound selection and move growing history persistence away from interactive UI work
- [x] run the physical LED engine at a real 50 FPS with time-interpolated waves and subpixel motion
- [x] add bounded missed-frame handling so delayed LED work cannot produce catch-up flashes
- [x] pace physical LED presentation on microsecond deadlines and latch every frame like coroNET 1
- [x] restore the fixed coroNET 1 RGBW smoothing step after calibration and perceptual conversion
- [x] rebuild step-quantized continuous movers across startup and all six animation categories with subpixel positions and continuously evolving light fields while preserving deliberately discrete effects
- [x] preserve all 336 coroNET 1 renderers as a separately selectable LEGACY library sharing the corresponding per-category animation position with NEW
- [x] give LED and audio real-time work priority over display and application workers
- [x] preserve partial I2S writes and expand the balanced audio DMA safety window
- [x] fade manual audio stops and track changes to digital silence before releasing I2S
- [x] restore the proven coroNET 1 native-rate stereo WAV path without software resampling
- [x] serialize SD lookup, decoding, rescanning, and OTA handoff through the audio worker
- [x] validate rapid sound changes and interrupted playback on target hardware without panic or I2S write failures
- [x] keep the display backlight off until the first complete LVGL boot frame is ready
- [x] complete the real-time LED, audio, startup, and color-correction refinement pass

### 0.5.x - Experience Complete

- [x] complete visual and interaction polish on the coroNET touchscreen
- [x] complete visual and interaction polish in the Android companion
- [x] complete visual and interaction polish in the local browser panel
- [x] align the primary wording, hierarchy, feedback, empty states, and error presentation across all three interfaces
- [x] harden touchscreen sliders and scrolling so vertical gestures cannot accidentally change settings
- [x] make screen-saver wake gestures safe and preserve the active page position across visual rebuilds

### 0.6.x - Reliability Audit And Physical Validation

- [x] audit every product subsystem and intentional omission against the final coroNET OS 1 firmware
- [x] restore OS 1-equivalent LED transition timing while retaining the fixed 50 FPS presentation path
- [x] harden rapid audio changes, Moonraker state recovery, startup allocation failures, and OTA maintenance handoff
- [x] verify the exact two-slot OTA partition layout and reject malformed release artifacts
- [x] validate the corrected touchscreen, Android, browser, LED, audio, Moonraker, OTA, and recovery paths exercised during the 0.6.x hardware-debug cycle
- [ ] validate Panda Breath discovery and direct control on physical hardware
- [ ] complete accessibility, localization, and touch-calibration review
- [x] correct the reproducible release-blocking issues found during the 0.6.x physical-validation cycle

### 0.7.x - Stability Testing

- [x] prepare a coordinated firmware, Android, OTA, recovery, and source baseline for tester use
- [x] retain measured stack margin and recovery protection under live Moonraker telemetry
- [x] remove redundant BLE scheduling dependencies while preserving BLE's own OTA and resource guards
- [ ] complete long-duration mixed-load testing with LED, audio, Moonraker, Wi-Fi, BLE, display, touch, browser, and Android active
- [ ] repeat printer disconnect, network loss, pairing, OTA, reinstall, SD recovery, and power-cycle scenarios
- [ ] triage and correct every reproducible defect reported by the reference unit and external testers
- [ ] complete Panda Breath hardware validation and remaining accessibility, localization, and touch-calibration review

### Production Qualification Milestone

- [ ] complete long-duration memory, WiFi, BLE, display, audio, LED, and control soak tests with zero LED deadline misses, zero I2S write failures, and zero unresolved partial audio writes
- [ ] complete repeated disconnect, restart, update, brownout, and power-failure recovery tests
- [ ] resolve all release-blocking defects and repeat the affected stability tests
- [x] complete build photography and wiring diagrams
- [x] document the BOM and reference hardware
- [x] provide release binaries and reproducible build notes
- [ ] record results of the physical stability checks separately from release versioning
- [ ] prepare Snapmaker contest submission material
