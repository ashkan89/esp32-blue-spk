---
type: "query"
date: "2026-10-09T16:46:00.799905+00:00"
question: "investigate EEPROM reads and writes for settings persistence and wear"
contributor: "graphify"
outcome: "useful"
source_nodes: ["saveAudioSettings", "saveLedSettings", "management_loop", "telemetry"]
---

# Q: investigate EEPROM reads and writes for settings persistence and wear

## Answer

Expanded graph vocabulary: settings save audio led telemetry load write. The graph identifies saveAudioSettings, saveLedSettings, management_loop and telemetry. Current-source verification found immediate MQTT LED and audio/EQ writes. These now coalesce after 1200 ms with reboot and standby flushes. Reads do not use erase endurance; pinned ESP-IDF 5.5.5 skips equal values. Clock and runtime have ten-minute checkpoints. Full current-source findings are in SETTINGS_PERSISTENCE_REVIEW.md.

## Outcome

- Signal: useful

## Source Nodes

- saveAudioSettings
- saveLedSettings
- management_loop
- telemetry