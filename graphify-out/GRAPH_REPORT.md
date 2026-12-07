# Graph Report - esp32-blue-spk  (2026-09-23)

## Corpus Check
- Large corpus: 109 files · ~672,489 words. Semantic extraction will be expensive (many Claude tokens). Consider running on a subfolder.

## Summary
- 1730 nodes · 4314 edges · 117 communities (100 shown, 17 thin omitted)
- Extraction: 81% EXTRACTED · 19% INFERRED · 0% AMBIGUOUS · INFERRED: 817 edges (avg confidence: 0.85)
- Token cost: 1,680 input · 620 output

## Community Hubs (Navigation)
- Df Player
- Ui Module
- Product Module
- Leds Module
- Settings Module
- Alarm Clock
- Player State
- Dashboard Module
- Soft Clock
- runStream Module
- Net Radio
- Main Module
- Management Module
- Os Module
- EncodedHistory Module
- Heap Guard
- Battery Module
- Print Report
- handleAvTransport Module
- handleSettingsGet Module
- Voice Module
- Toast Module
- Test Arabic Shaping
- Net Radio
- Setup Module
- Dlna Module
- Make Voice Clips
- Telemetry Module
- Verify Module
- Src Audio Eq
- Power Module
- Test Iram Safety
- Esc Module
- loadSettings Module
- Board Caps
- Ota Guard
- Pathlib Module
- Product Support
- Iram Reclaim
- Product Module
- Audio Probe
- fetchLatestRelease Module
- Package Json
- Home Assistant
- String Module
- BoardCaps Module
- LoudVolumeControl Module
- Test Settings Backup
- onMessage Module
- requireAuth Module
- Arduino Module
- Dlna Loop
- Render Module
- RadioOutput Module
- Text Arabic
- Stdint Module
- Embed Web
- PendingReply Module
- Version 4 Operation And
- Scene Module
- Firmware And Dashboard CI
- loadSettings Module
- HaStatus Module
- HaConfig Module
- Management Module
- UpdateState Module
- PackageHeader Module
- Decoder Module
- Player State
- Esp32 Blue Spk Web
- Test Helix Guard
- copyString Module
- Entity Module
- Version 4 Product Implementation
- Preview Web Cjs
- Bits Module
- Request Module
- Subscription Module
- loadDfLibrary Module
- Signed SPK Firmware Updates
- Scratch Module
- GithubRelease Module
- Options Module
- Request Module
- Favorite Module
- WROOM And WROVER Dual
- Voice Phrase Catalog
- Test Partitions
- CoeffSet Module
- Parked Module
- Id3Skip Module
- Speaker Favicon
- macString Module
- Version 4 Daily Use
- Provisioning And Local Network
- Http Body Guard
- buildState Module
- Event Module
- ScratchRegion Module
- WebSession Module
- Pinned ESP32 Audio Toolchain
- Audio Configuration Ownership
- BatteryState Module
- BatteryStatus Module
- DfLedMode Module
- DfLoop Module
- DfPin Module
- DfSource Module
- DfState Module
- DfStatus Module
- DlnaStatus Module
- LedConfig Module
- StatusLedState Module
- RadioState Module
- RadioStation Module
- RadioStatus Module

## God Nodes (most connected - your core abstractions)
1. `Settings` - 44 edges
2. `setup()` - 41 edges
3. `print_report()` - 37 edges
4. `handleStatus()` - 37 edges
5. `handleSettingsGet()` - 36 edges
6. `runStream()` - 34 edges
7. `loop()` - 31 edges
8. `product_command()` - 31 edges
9. `toast()` - 31 edges
10. `handleDfPlayer()` - 30 edges

## Surprising Connections (you probably didn't know these)
- `Reproducible Releases and Behavioral Tests` --semantically_similar_to--> `Firmware and Dashboard CI`  [INFERRED] [semantically similar]
  PRODUCT_REVIEW.md → .github/workflows/verify.yml
- `Target-Checked Update Compatibility` --semantically_similar_to--> `Signed SPK Firmware Updates`  [INFERRED] [semantically similar]
  PRODUCT_REVIEW.md → PRODUCTION.md
- `Signed Firmware Update UI` --semantically_similar_to--> `Signed SPK Firmware Updates`  [INFERRED] [semantically similar]
  web/index.html → PRODUCTION.md
- `Fail-Closed Production Signing` --rationale_for--> `Signed SPK Firmware Updates`  [INFERRED]
  IMPLEMENTATION_PLAN.md → PRODUCTION.md
- `Coherent Product Feature Roadmap` --semantically_similar_to--> `Version 4 Daily-Use Features`  [INFERRED] [semantically similar]
  PRODUCT_REVIEW.md → PRODUCTION.md

## Import Cycles
- None detected.

## Hyperedges (group relationships)
- **Version 4 Delivery and Evidence** — implementation_plan_product_implementation, production_version_4_operation_guide, validation_validation_record, _github_workflows_verify_firmware_and_dashboard_ci [INFERRED 0.95]
- **Signed Update Assurance Chain** — product_review_update_compatibility, production_signed_spk_updates, production_delayed_health_confirmation, web_index_signed_firmware_ui, validation_host_browser_checks [INFERRED 0.95]
- **Hardware Qualification Evidence** — implementation_plan_physical_qualification, production_hardware_qualification_gates, validation_open_hardware_gates, readme_manual_hardware_test_checklist [INFERRED 0.95]

## Communities (117 total, 17 thin omitted)

### Community 0 - "Df Player"
Cohesion: 0.07
Nodes (84): Op, queue, applyDevices(), Command, cmd, op, param, DfLedMode (+76 more)

### Community 1 - "Ui Module"
Cohesion: 0.07
Nodes (63): MqSlot, ps_device_name(), apply_brightness(), compose_transition(), AudioVis, BatteryStatus, PlayerInfo, detect_events() (+55 more)

### Community 2 - "Product Module"
Cohesion: 0.10
Nodes (45): littlefs, alarm_set_volume(), alarm_stop_audio(), management_media_action(), management_radio_mode(), management_update_busy(), mediaBluetooth(), physical_controls_begin() (+37 more)

### Community 3 - "Leds Module"
Cohesion: 0.11
Nodes (46): rmt_tx, applyLightCommand(), band_avg(), blu_of(), build_gamma(), commit(), AudioVis, LedConfig (+38 more)

### Community 4 - "Settings Module"
Cohesion: 0.05
Nodes (42): EqConfig, LedConfig, VoiceConfig, Settings, adminPassword, apAlways, apPassword, batteryCalibration (+34 more)

### Community 5 - "Alarm Clock"
Cohesion: 0.12
Nodes (38): Alarm, AlarmChimeFn, AlarmStatus, AlarmStopFn, AlarmVolumeFn, alarm_begin(), alarm_command(), alarm_dismiss() (+30 more)

### Community 6 - "Player State"
Cohesion: 0.11
Nodes (39): esp_a2d_audio_state_t, esp_a2d_connection_state_t, esp_avrc_playback_stat_t, PsSource, df_player_loop(), on_audio_state_changed(), on_avrc_connection_state(), on_avrc_metadata() (+31 more)

### Community 7 - "Dashboard Module"
Cohesion: 0.06
Nodes (37): ALARM_SOURCES, CAP_PAGES, CLK_DAY, CLK_MON, CLK_SRC, clockFromStatus(), clockText(), DAY_NAMES (+29 more)

### Community 8 - "Soft Clock"
Cohesion: 0.12
Nodes (35): ClockSource, esp_sntp, RtcState, adopt_network_time(), apply_epoch(), apply_timezone(), bcd_to_bin(), bin_to_bcd() (+27 more)

### Community 9 - "runStream Module"
Cohesion: 0.10
Nodes (32): board_alloc(), board_free(), arenaRelease(), decoderMemoryFits(), prebufferBytes(), ringRead(), ringWrite(), ringWriteAudio() (+24 more)

### Community 10 - "Net Radio"
Cohesion: 0.15
Nodes (31): audiohttp, codecaachelix, codecmp3helix, MetaDataType, adoptMetadata(), containsCI(), copyString(), RadioState (+23 more)

### Community 11 - "Main Module"
Cohesion: 0.13
Nodes (28): audiotools, esp_gap_bt_api, audio_probe_feed(), Frame, check_loop_stack(), dac_busy(), loop(), Note (+20 more)

### Community 12 - "Management Module"
Cohesion: 0.10
Nodes (27): base64, espmdns, gcm, md, nvs_flash, platform_util, requesthandler, authenticated() (+19 more)

### Community 13 - "Os Module"
Cohesion: 0.09
Nodes (21): glob, os, find_esptool_python(), Install early Device Guard workarounds needed by the ESP32 platform., Return the PlatformIO-core Python that can import tool-esptoolpy., Route the platform's direct esptool subprocess calls through Python., run_with_python_esptool(), A list of rows of '#'/'.' for one line of text. (+13 more)

### Community 14 - "EncodedHistory Module"
Cohesion: 0.12
Nodes (12): array, audio_eq, cassert, cmath, cstdio, encoded_history, EncodedHistory, capacity_ (+4 more)

### Community 15 - "Heap Guard"
Cohesion: 0.11
Nodes (24): Census, active, badState, badStateValue, bound, timeWait, truncated, twDashboard (+16 more)

### Community 16 - "Battery Module"
Cohesion: 0.18
Nodes (23): battery_begin(), battery_calibration_for(), battery_command(), battery_configure(), battery_critical(), battery_loop(), battery_percent(), battery_present() (+15 more)

### Community 17 - "Print Report"
Cohesion: 0.12
Nodes (19): esp_chip_info, esp_mac, esp_partition, esp_system, esp_reset_reason_t, diagnostics_command(), print_partitions(), print_report() (+11 more)

### Community 18 - "handleAvTransport Module"
Cohesion: 0.20
Nodes (23): NetworkClient, copyString(), formatDuration(), fromUpnpVolume(), handleAvTransport(), handleConnectionManager(), handleRenderingControl(), handleSubscribe() (+15 more)

### Community 19 - "handleSettingsGet Module"
Cohesion: 0.10
Nodes (22): handleSettingsGet(), power_auto_blind(), power_note_activity(), soft_clock_auto_sync(), soft_clock_dst_active(), soft_clock_network_synced(), soft_clock_use_24h(), soft_clock_zone() (+14 more)

### Community 20 - "Voice Module"
Cohesion: 0.20
Nodes (22): categoryAllowed(), clamp16(), clipGain(), VoiceConfig, decodeNibble(), duckTarget(), loadClip(), nextOutputSample() (+14 more)

### Community 21 - "Toast Module"
Cohesion: 0.23
Nodes (23): api(), applyCapabilities(), clockPref(), deviceAction(), df(), display(), doRestore(), loadAlarms() (+15 more)

### Community 22 - "Test Arabic Shaping"
Cohesion: 0.16
Nodes (20): build_forms(), build_joining(), emit(), main(), parse_cpp(), [(base, iso, fin, ini, med)] for every letter with shapes., A 256-entry class per codepoint in U+0600..U+06FF., Generates -- and checks -- the shaping tables in src/text_arabic.cpp. Arabic… (+12 more)

### Community 23 - "Net Radio"
Cohesion: 0.14
Nodes (21): currentVolume(), mediaRadio(), mediaTarget(), serviceStartupUpdateCheck(), startGithubJob(), updateSnapshot(), RadioStation, RadioStatus (+13 more)

### Community 24 - "Setup Module"
Cohesion: 0.17
Nodes (21): BoardCap, I2SConfig, board_can(), board_cap_name(), board_why_not(), esp_reset_reason_t, heap_mark(), make_i2s_config() (+13 more)

### Community 25 - "Dlna Module"
Cohesion: 0.20
Nodes (19): errno, esp_random, new, sockets, announce(), buildIdentity(), dlna_begin(), dlna_command() (+11 more)

### Community 26 - "Make Voice Clips"
Cohesion: 0.15
Nodes (20): io, adpcm_encode(), c_identifier(), clamp16(), emit(), list_voices(), load_phrases(), main() (+12 more)

### Community 27 - "Telemetry Module"
Cohesion: 0.16
Nodes (16): preferences, power_saving(), fill(), persistRuntime(), readTemperature(), serviceUptime(), telemetry_at(), telemetry_begin() (+8 more)

### Community 28 - "Verify Module"
Cohesion: 0.17
Nodes (9): cryptography_exceptions, cryptography_hazmat_primitives_asymmetric, main(), main(), package(), validate_image(), verify(), Exercise the real package implementation, including hostile inputs. (+1 more)

### Community 29 - "Src Audio Eq"
Cohesion: 0.21
Nodes (19): audio_eq_command(), audio_eq_configure(), audio_eq_defaults(), audio_eq_get(), audio_eq_headroom_db(), audio_eq_set_sample_rate(), Biquad, a1 (+11 more)

### Community 30 - "Power Module"
Cohesion: 0.16
Nodes (18): esp_bt, esp_bt_main, esp_sleep, esp_wifi, rtc_io, ota_health_pending(), apply(), busy() (+10 more)

### Community 31 - "Test Iram Safety"
Cohesion: 0.17
Nodes (15): check(), Enforce linked-image budgets. Runtime reserves still require device tests., cache_disabled_references(), elf_symbols(), main(), nm(), Path, Symbols referenced by archives that sections.ld places in IRAM. (+7 more)

### Community 32 - "Esc Module"
Cohesion: 0.12
Nodes (19): alarmCloseEditor(), alarmEdit(), alarmPaintEditor(), alarmPost(), confirmDo(), confirmInstall(), esc(), fmtCountdown() (+11 more)

### Community 33 - "loadSettings Module"
Cohesion: 0.15
Nodes (19): fillTimeouts(), fmtIdle(), fmtSecs(), indicatorText(), ledAudioLine(), ledLabels(), ledLiveStatus(), ledPick() (+11 more)

### Community 34 - "Board Caps"
Cohesion: 0.13
Nodes (15): esp_err, esp_flash, esp_heap_caps, esp_psram, board_buffer_budget(), board_caps_begin(), board_ptr_in_psram(), mib() (+7 more)

### Community 35 - "Ota Guard"
Cohesion: 0.18
Nodes (14): esp_ota_ops, pk, sha256, flashFromStream(), acceptHeader(), fail(), ota_health_begin(), ota_health_tick() (+6 more)

### Community 36 - "Pathlib Module"
Cohesion: 0.21
Nodes (12): argparse, cryptography_hazmat_primitives, hashlib, json, pathlib, re, Build and sign both boards locally. Never uploads a release or flashes a unit., Build a bounded DFPlayer catalog from /01/001.mp3 or /MP3/0001.mp3. Usage:… (+4 more)

### Community 37 - "Product Support"
Cohesion: 0.14
Nodes (16): esp_bt_gap_cb_event_t, esp_bt_gap_cb_param_t, SpeakerSink, BluetoothA2DPSink, ota_health_state(), JsonObject, encode(), product_pairing_allowed() (+8 more)

### Community 38 - "Iram Reclaim"
Cohesion: 0.16
Nodes (16): cache_disabled_undefined(), find_ld_dir(), libc_member_symbols(), move_calendar_to_flash(), nm_tool(), Reclaim IRAM that is being spent on a silicon erratum neither target has. THE…, 2 = everything, 1 = ROM redirect only, 0 = stock link., The framework's ld directory, found through the linker's search path. Located… (+8 more)

### Community 39 - "Product Module"
Cohesion: 0.21
Nodes (14): catalogTracks, durationText(), loadAlternativeEditor(), loadCatalog(), loadFavoriteEditor(), loadSceneEditor(), productAction(), productLoad() (+6 more)

### Community 40 - "Audio Probe"
Cohesion: 0.17
Nodes (14): freertos, math, semphr, analyse_locked(), audio_probe_frame(), audio_probe_init(), audio_probe_last_active(), audio_probe_peak_db() (+6 more)

### Community 41 - "fetchLatestRelease Module"
Cohesion: 0.15
Nodes (16): HTTPClient, NetworkClientSecure, downloadAndFlash(), fetchLatestRelease(), GithubJob, install, pattern, repo (+8 more)

### Community 42 - "Package Json"
Cohesion: 0.12
Nodes (12): devDependencies, @playwright/test, name, private, scripts, preview, test, version (+4 more)

### Community 43 - "Home Assistant"
Cohesion: 0.25
Nodes (14): pubsubclient, addDevice(), brokerError(), connectBroker(), JsonObject, discoverAlarm(), discoverLight(), discoverTableEntity() (+6 more)

### Community 44 - "String Module"
Cohesion: 0.21
Nodes (16): alarm_count(), String, base64Decode(), base64Encode(), cleanDeviceName(), cleanHostname(), colorText(), esp_bd_addr_t (+8 more)

### Community 45 - "BoardCaps Module"
Cohesion: 0.12
Nodes (16): BoardCaps, chip_model, chip_revision, degraded, degraded_reason, flash_configured_bytes, flash_ok, flash_physical_bytes (+8 more)

### Community 46 - "LoudVolumeControl Module"
Cohesion: 0.15
Nodes (9): A2DPVolumeControl, audio_eq_process(), softClip(), Frame, LoudVolumeControl, CEILING, KNEE, ROOM (+1 more)

### Community 47 - "Test Settings Backup"
Cohesion: 0.18
Nodes (13): hmac, check_crypto(), derive_like_firmware(), function_body(), keys_assigned(), keys_referenced(), main(), The text of one free function, from its signature to the next one. Matches a… (+5 more)

### Community 48 - "onMessage Module"
Cohesion: 0.19
Nodes (15): alarm_sleep_standby_default(), audio_eq_active(), audio_eq_hw_preset(), audio_eq_preset_gains(), audio_eq_preset_name(), onMessage(), handleAudioGet(), handleAudioSave() (+7 more)

### Community 49 - "requireAuth Module"
Cohesion: 0.35
Nodes (15): applyBatterySettings(), JsonDocument, handleBattery(), handleDeviceAction(), handleDevices(), handleLeds(), handleMedia(), handleSettingsSave() (+7 more)

### Community 50 - "Arduino Module"
Cohesion: 0.14
Nodes (4): arduinojson, cstring, mutex, strings

### Community 51 - "Dlna Loop"
Cohesion: 0.22
Nodes (14): DlnaTransport, DlnaStatus, currentTransport(), dlna_loop(), dlna_snapshot(), expireSubscriptions(), parkClient(), sendNotify() (+6 more)

### Community 52 - "Render Module"
Cohesion: 0.14
Nodes (14): drawChart(), fmtBytes(), fmtMem(), fmtTime(), fmtUp(), render(), renderBattery(), renderDf() (+6 more)

### Community 53 - "RadioOutput Module"
Cohesion: 0.17
Nodes (10): AudioInfo, AudioOutput, RadioOutput, channels, fadeRemaining, fadeTotal, lastRate, stereo (+2 more)

### Community 54 - "Text Arabic"
Cohesion: 0.31
Nodes (12): ArabicForms, base, form, bidi_class(), find_forms(), is_arabic_block(), joining_class(), mirrored() (+4 more)

### Community 55 - "Stdint Module"
Cohesion: 0.26
Nodes (4): algorithm, stddef, stdint, string

### Community 56 - "Embed Web"
Cohesion: 0.21
Nodes (6): gzip, Compress the embedded dashboard before C++ compilation. web/ contains the…, build(), CatalogTests, tempfile, unittest

### Community 57 - "PendingReply Module"
Cohesion: 0.18
Nodes (12): IPAddress, PendingReply, dueAt, port, st, to, used, servicePending() (+4 more)

### Community 58 - "Version 4 Operation And"
Cohesion: 0.20
Nodes (12): Historical Production-Readiness Review, Dual-Board Internet Radio Policy, Helix Allocation-Failure Guard, Optional Physical Controls, Restart-Based Bluetooth and Wi-Fi Profiles, Ring Gamma and Linear Brightness Pipeline, Version 4 Operation and Release Guide, Classic ESP32 Hardware Requirement (+4 more)

### Community 59 - "Scene Module"
Cohesion: 0.17
Nodes (12): Scene, brightness, color, effect, enabled, eq, mode, name (+4 more)

### Community 60 - "Firmware And Dashboard CI"
Cohesion: 0.18
Nodes (11): Firmware and Dashboard CI, Four-Target Firmware Build Matrix, Validation Artifacts, Explicit Memory and Timing Budgets, Reproducible Releases and Behavioral Tests, cryptography 50.0.1, Development Dependencies, PlatformIO 6.1.19 (+3 more)

### Community 61 - "loadSettings Module"
Cohesion: 0.18
Nodes (11): PowerMode, SleepMode, loadBlob(), loadSettings(), management_device_name(), management_df_defaults(), power_configure(), power_configure_sleep() (+3 more)

### Community 62 - "HaStatus Module"
Cohesion: 0.18
Nodes (11): HaState, ha_command(), ha_status(), HaStatus, connectedAt, connects, discoveryDone, error (+3 more)

### Community 63 - "HaConfig Module"
Cohesion: 0.18
Nodes (11): ha_get(), HaConfig, baseTopic, discovery, discoveryPrefix, enabled, host, password (+3 more)

### Community 64 - "Management Module"
Cohesion: 0.31
Nodes (10): poll_reset_button_headless(), service_mode_switch(), RadioMode, StatusLedState, management_led_state(), management_mode_name(), management_next_mode(), management_stored_radio_mode() (+2 more)

### Community 65 - "UpdateState Module"
Cohesion: 0.18
Nodes (11): UpdateState, assetName, available, busy, done, message, phase, releaseName (+3 more)

### Community 66 - "PackageHeader Module"
Cohesion: 0.20
Nodes (10): PackageHeader, digest, imageBytes, magic, schema, settingsSchema, signature, signatureBytes (+2 more)

### Community 67 - "Decoder Module"
Cohesion: 0.20
Nodes (10): Decoder, consumed, data, index, next, phase, predictor, prev (+2 more)

### Community 68 - "Player State"
Cohesion: 0.22
Nodes (3): atomic, esp_a2dp_api, esp_avrc_api

### Community 69 - "Esp32 Blue Spk Web"
Cohesion: 0.22
Nodes (9): Dashboard Coherence and Accessibility, LittleFS Storage Safety Policy, Named Local Library and Backups, esp32-blue-spk Web Dashboard, Dashboard CSS and JavaScript Assets, Device Management Interface, Home Assistant over MQTT Interface, Media and Radio Controls (+1 more)

### Community 70 - "Test Helix Guard"
Cohesion: 0.33
Nodes (7): guarded(), patch_tree(), prepare_helix(), Make pinned libhelix allocation failures recoverable in project-local deps.…, replace_once(), Fault-inject allocations in the guarded, pinned Helix headers., shutil

### Community 71 - "copyString Module"
Cohesion: 0.31
Nodes (9): buildTopics(), copyString(), HaState, ha_begin(), ha_configure(), ha_defaults(), setError(), slugify() (+1 more)

### Community 72 - "Entity Module"
Cohesion: 0.22
Nodes (9): Entity, command, component, deviceClass, icon, key, name, object (+1 more)

### Community 73 - "Version 4 Product Implementation"
Cohesion: 0.25
Nodes (8): Fail-Closed Production Signing, Physical Qualification, Version 4 Product Implementation, Authenticated Redacted Field Diagnostics, Four Release Slices and Acceptance Gates, Hardware Integration and Qualification Gates, Manual Hardware Test Checklist, Open Hardware Validation Gates

### Community 74 - "Preview Web Cjs"
Cohesion: 0.25
Nodes (7): ref_node_fs, ref_node_http, ref_node_path, fs, http, path, root

### Community 75 - "Bits Module"
Cohesion: 0.29
Nodes (3): Bits, Font, (advance, width, height, x, y, [(lx,ly)...set pixels]).

### Community 76 - "Request Module"
Cohesion: 0.25
Nodes (8): Request, callback, contentLength, method, path, sid, soapAction, userAgent

### Community 77 - "Subscription Module"
Cohesion: 0.25
Nodes (8): Subscription, avTransport, callback, expiresAt, notifyPending, seq, sid, used

### Community 78 - "loadDfLibrary Module"
Cohesion: 0.36
Nodes (8): dfLibPoll(), dfNowLine(), dfOpen(), dfPlayFrom(), dfRenderTracks(), dfSource(), loadDfLibrary(), renderDfLibrary()

### Community 79 - "Signed SPK Firmware Updates"
Cohesion: 0.29
Nodes (7): Health-Gated OTA Rollback, Target-Checked Update Compatibility, Application-Level Update Authenticity, Delayed Application Health Confirmation, Signed SPK Firmware Updates, Signed OTA and Settings Backup, Signed Firmware Update UI

### Community 80 - "Scratch Module"
Cohesion: 0.29
Nodes (7): Scratch, args, body, out, ssdp, uri, xml

### Community 81 - "GithubRelease Module"
Cohesion: 0.29
Nodes (7): GithubRelease, assetName, assetSize, assetUrl, name, tag, url

### Community 82 - "Options Module"
Cohesion: 0.29
Nodes (7): Options, balance, mono, startupVolume, sunriseMinutes, verifiedTls, volumeMax

### Community 83 - "Request Module"
Cohesion: 0.33
Nodes (6): Request, changed, name, play, station, url

### Community 84 - "Favorite Module"
Cohesion: 0.33
Nodes (6): Favorite, enabled, folder, mode, name, track

### Community 85 - "WROOM And WROVER Dual"
Cohesion: 0.40
Nodes (5): Enforced Capability Contract, Backend Capability Enforcement, Compile-Time Pin Safety, WROOM and WROVER Dual-Target Architecture, Radio Profile and Audio Source Separation

### Community 86 - "Voice Phrase Catalog"
Cohesion: 0.40
Nodes (5): Spoken Announcements, Custom Device-Name Announcements, Fixed System Announcements, Voice Clip Generator, Voice Phrase Catalog

### Community 87 - "Test Partitions"
Cohesion: 0.50
Nodes (4): main(), parse(), Path, Check partitions/esp32_16mb_ota.csv against what the chip and the build need.…

### Community 88 - "CoeffSet Module"
Cohesion: 0.40
Nodes (5): CoeffSet, active, band, headroom, preamp

### Community 89 - "Parked Module"
Cohesion: 0.40
Nodes (5): Parked, client, deadline, serve, used

### Community 90 - "Id3Skip Module"
Cohesion: 0.40
Nodes (5): Id3Skip, checked, head, headLen, pending

### Community 91 - "Speaker Favicon"
Cohesion: 0.50
Nodes (5): Audio Playback, Speaker Favicon, Green-to-Blue Gradient, Sound Waves, Speaker Glyph

### Community 92 - "macString Module"
Cohesion: 0.50
Nodes (4): arduino_event_id_t, arduino_event_info_t, macString(), onWifiEvent()

### Community 93 - "Version 4 Daily Use"
Cohesion: 0.50
Nodes (4): Coherent Product Feature Roadmap, Dependable Everyday Audio Appliance, Version 4 Daily-Use Features, Overview Feature Cards

### Community 94 - "Provisioning And Local Network"
Cohesion: 0.50
Nodes (4): Unique Per-Device Provisioning, Provisioning and Local-Network Security, Trusted LAN Deployment Boundary, Dashboard Login Session

### Community 95 - "Http Body Guard"
Cohesion: 0.67
Nodes (3): guarded(), Compile a project-local WebServer parser with a pre-body admission hook.…, replace_parser()

### Community 96 - "buildState Module"
Cohesion: 0.67
Nodes (4): df_player_active(), buildState(), JsonDocument, playingWhat()

### Community 97 - "Event Module"
Cohesion: 0.50
Nodes (4): Event, code, ms, value

### Community 98 - "ScratchRegion Module"
Cohesion: 0.67
Nodes (3): ScratchRegion, size, slot

### Community 99 - "WebSession Module"
Cohesion: 0.67
Nodes (3): WebSession, expires, token

## Knowledge Gaps
- **307 isolated node(s):** `name`, `private`, `version`, `test`, `preview` (+302 more)
  These have ≤1 connection - possible missing edges or undocumented components. (Counts symbols only; 523 node(s) total have ≤1 connection when file, concept and rationale nodes are included.)
- **17 thin communities (<3 nodes) omitted from report** — run `graphify query` to explore isolated nodes.

## Suggested Questions
_Questions this graph is uniquely positioned to answer:_

- **Why does `Settings` connect `Settings Module` to `Management Module`, `String Module`, `HaConfig Module`?**
  _High betweenness centrality (0.071) - this node is a cross-community bridge._
- **Why does `BoardCaps` connect `BoardCaps Module` to `Stdint Module`?**
  _High betweenness centrality (0.024) - this node is a cross-community bridge._
- **Why does `Scene` connect `Scene Module` to `Product Module`?**
  _High betweenness centrality (0.022) - this node is a cross-community bridge._
- **Are the 20 inferred relationships involving `String` (e.g. with `publishDiscovery()` and `publishState()`) actually correct?**
  _`String` has 20 INFERRED edges - model-reasoned connections that need verification._
- **Are the 35 inferred relationships involving `setup()` (e.g. with `alarm_begin()` and `alarm_set_hooks()`) actually correct?**
  _`setup()` has 35 INFERRED edges - model-reasoned connections that need verification._
- **Are the 30 inferred relationships involving `print_report()` (e.g. with `audio_probe_last_active()` and `audio_probe_peak_db()`) actually correct?**
  _`print_report()` has 30 INFERRED edges - model-reasoned connections that need verification._
- **Are the 30 inferred relationships involving `handleStatus()` (e.g. with `alarm_status()` and `battery_snapshot()`) actually correct?**
  _`handleStatus()` has 30 INFERRED edges - model-reasoned connections that need verification._