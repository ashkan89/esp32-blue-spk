---
type: "query"
date: "2026-10-11T19:18:28.932757+00:00"
question: "Investigate LED indicator flow for radio and UPnP"
contributor: "graphify"
outcome: "useful"
source_nodes: ["management_led_state()", "update_status_led()", "status_led_tick()"]
---

# Q: Investigate LED indicator flow for radio and UPnP

## Answer

Expanded vocabulary: led status radio upnp source state streaming tick. management_led_state previously returned LED_IDLE whenever Wi-Fi was connected, masking network playback. Radio and UPnP share net_radio decoder state; the selector now shows opening, buffering, playing, paused, retry and error patterns. DFPlayer resumed playback takes precedence over an old stream error. LED tick restarts patterns on state changes and after blips, suppresses blips for urgent warnings, and critical battery survives timed mode. Verified using simulated GPIO and time tests of the real driver and selector.

## Outcome

- Signal: useful

## Source Nodes

- management_led_state()
- update_status_led()
- status_led_tick()