#pragma once

#include <Arduino.h>
#include "app_config.h"
#include "status_led.h"

class BluetoothA2DPSink;

/*
 * Radio mode.
 *
 * This chip has one 2.4 GHz front end shared by Wi-Fi and Bluetooth Classic,
 * and each mode gives it to exactly one job. Whichever half of the Bluetooth
 * controller a mode does not use is handed back at boot, and that is where the
 * heap the dashboard and the OTA download need comes from.
 *
 *   MANAGEMENT  Wi-Fi is up -- station if a network is configured, the setup
 *               access point if not -- and the dashboard is reachable.
 *               Bluetooth is not started at all, and its RAM is handed back.
 *   BLUETOOTH   the A2DP sink owns the antenna. Wi-Fi is never initialised.
 *   DFPLAYER    Wi-Fi exactly as in MANAGEMENT -- station if a network is
 *               saved, the setup access point if not, dashboard either way --
 *               and the audio comes from a DFPlayer Mini instead of the radio.
 *               The whole Bluetooth controller is released, because neither
 *               half of it is used: the DFPlayer speaks 9600 baud serial and
 *               produces its own analog output, so nothing about this mode
 *               wants the antenna and Wi-Fi gets all of it.
 *
 * Switching from the BOOT menu or dashboard takes effect
 * through a restart, so every mode begins from a clean radio.
 *
 * On BLE, and why there is none.
 *
 * This is a classic ESP32, Bluetooth 4.2. LE Audio -- the profile that carries
 * music over Bluetooth Low Energy -- needs 5.2 silicon and does not exist here,
 * and BLE 4.2 sustains a small fraction of what stereo music costs. So BLE
 * could only ever have been a control channel, and the dashboard and the setup
 * access point already are one. Audio is A2DP (BR/EDR) or the DFPlayer, and
 * provisioning is the setup access point's job in both modes that raise one.
 */
enum RadioMode : uint8_t {
  RADIO_MODE_MANAGEMENT = 0,
  RADIO_MODE_BLUETOOTH = 1,
  RADIO_MODE_DFPLAYER = 2,
  RADIO_MODE_COUNT
};

/// Whether a mode brings up the Wi-Fi driver and the dashboard.
inline bool radio_mode_has_wifi(RadioMode mode) {
  return mode != RADIO_MODE_BLUETOOTH;
}

/// Whether a mode starts Bluetooth Classic and the A2DP sink. This is also the
/// only mode that starts Bluetooth at all.
inline bool radio_mode_has_a2dp(RadioMode mode) {
  return mode == RADIO_MODE_BLUETOOTH;
}

/// Whether a mode drives the DFPlayer Mini. Nothing else in the firmware talks
/// to it, so this is also "is the DFPlayer the audio source".
inline bool radio_mode_has_dfplayer(RadioMode mode) {
  return mode == RADIO_MODE_DFPLAYER;
}

#if MANAGEMENT_ENABLED

// Reads the persisted Bluetooth name. The returned pointer remains valid for
// the lifetime of the program and is available before management_begin().
const char *management_device_name(const char *fallback);

/// The mode this boot is running in. Available after management_begin().
RadioMode management_radio_mode();

/*
 * The stored mode, readable BEFORE management_begin() has run.
 *
 * There is exactly one caller and one reason: I2S has to be started before
 * either radio (see the note at its begin() in main.cpp), and how much DMA it
 * should claim depends on which of them is about to run. Bluetooth has the
 * whole heap to itself and takes the generous buffer; a Wi-Fi mode is going to
 * spend the same memory on the dashboard, the decoder and the UPnP renderer.
 *
 * Reads NVS directly and has no side effects beyond opening the settings, which
 * management_device_name() has already done by then. If the boot sentinel later
 * forces the mode elsewhere it can only force it TOWARDS Wi-Fi, so the answer
 * here is never less conservative than the truth.
 */
RadioMode management_stored_radio_mode();

/// The next one in the cycle, for the BOOT button and the console:
/// Wi-Fi -> Bluetooth -> DFPlayer -> Wi-Fi.
RadioMode management_next_mode();

/// Human-readable, for the console and the display.
const char *management_mode_name(RadioMode mode);

/// Persists the mode and restarts into it. Does not return.
void management_switch_mode(RadioMode mode);
void management_reboot();
bool management_store_display_brightness(uint8_t level);

// Starts whatever this mode needs. In MANAGEMENT and DFPLAYER that is Wi-Fi
// provisioning, the HTTP dashboard and the OTA services; in BLUETOOTH it reads
// the stored settings and otherwise leaves the radio alone.

void management_begin(BluetoothA2DPSink &sink);

// Services HTTP requests and deferred operations. Must be called from loop().
void management_loop();

// True while the setup access point is up.
bool management_ap_running();

// Clears every stored setting and every Bluetooth bond. Does NOT reboot: the
// BOOT button is also the download-mode strap, so the caller has to wait for it
// to be released before restarting.
void management_factory_reset();

// Told by main.cpp so the dashboard can report whether Bluetooth is live.
void management_set_bt_active(bool active);

/*
 * Applies one media action to whatever source this radio mode is running.
 *
 * `action` is one of play, pause, toggle, stop, next, previous, forward,
 * rewind, volume or mute; `value` is the 0..127 level and is ignored by the
 * rest. The point of it being here rather than in the web handler is that there
 * are now four callers -- the dashboard, MQTT, the alarm's fade ramp and the
 * serial console -- and "which source is live this boot" is a question with one
 * right answer that none of them should be re-deriving.
 *
 * Returns false when the action could not be carried out, which is a real
 * outcome rather than an error: there is no next track on an internet radio
 * stream and no seek on a DFPlayer, and a caller that cannot act on that is
 * free to ignore it.
 */
bool management_media_action(const char *action, int value);

/*
 * Schedules the sound, announcement and Home Assistant settings for NVS after
 * 1.2 seconds without another change. An orderly reboot flushes pending saves.
 *
 * The same shape as management_store_leds() and there for the same reason: the
 * live objects are owned by audio_eq, voice and home_assistant, and the console
 * and MQTT can both reach them directly. Without this, a preset picked over
 * MQTT would be forgotten at the next reboot.
 */
void management_store_audio();

/*
 * True while the firmware updater is holding a TLS session.
 *
 * There is room on this chip for exactly one. A handshake against the Mozilla
 * root bundle costs a 16 kB task stack and forty to fifty kilobytes of mbedtls
 * context, and the internet radio's https path wants the same again -- and when
 * the second one cannot get it, the failure is not a returned error. mbedtls
 * allocation failures surface deep inside lwIP and the IDF's socket layer,
 * which assert rather than unwind, and what the owner sees is a panic in the
 * timer task with a corrupted heap behind it.
 *
 * So the two take turns. The radio asks this before opening a stream and waits
 * out its backoff if the answer is yes. The updater stops radio playback and
 * waits for the worker to release its stream resources before opening TLS.
 */
bool management_update_busy();

struct ManagementUpdateStatus {
  char phase[16];
  char message[128];
  char latestVersion[40];
  char releaseUrl[192];
  uint32_t done, total;
  bool available, busy;
};
// Loop task only; uses the same signed release path as the dashboard.
bool management_update_request(bool install);
void management_update_status(ManagementUpdateStatus *out);

/*
 * The announcement mapped to one Bluetooth address, or voice_clip_count() when
 * there is none.
 *
 * This is how "announce which phone connected" is answered on a device with no
 * speech synthesiser: the owner adds the phrase to scripts/voice_phrases.txt,
 * regenerates the clips, and points the phone at it from the Sound page. The
 * address is passed as a plain six-byte array rather than as esp_bd_addr_t so
 * this header stays free of the Bluetooth stack in the modes that release it.
 */
uint8_t management_voice_clip_for(const uint8_t *addr);

/*
 * The DFPlayer's stored start-up values, for main.cpp to hand to the driver.
 *
 * The module keeps nothing across a power cycle -- not the volume, not the
 * source, not the EQ -- so every boot has to tell it again, and these are what
 * the dashboard's "save as startup defaults" button stored. Plain integers
 * rather than the driver's enums so management.h does not have to include
 * df_player.h, which would drag hw_config.h into every mode.
 *
 * Any pointer may be null. Values are on the module's own scales: source is a
 * DfSource, volume is 0..DF_VOLUME_MAX, loop is a DfLoop.
 */
void management_df_defaults(uint8_t *source, uint8_t *volume, uint8_t *eq,
                           uint8_t *loop, uint8_t *loopFolder, bool *autoplay);

/*
 * Schedules the live WS2812 configuration for NVS after 1.2 seconds without
 * another change. An orderly reboot flushes pending saves.
 *
 * The dashboard does not need this -- it goes through /api/leds, which persists
 * on its own after the sliders stop moving. This is for MQTT and the serial console,
 * which reaches leds_configure() directly and would otherwise be the one way to
 * change a setting that does not survive a reboot.
 */
void management_store_leds();

// Flush pending audio/lighting changes before the loop stops for standby.
void management_flush_settings();

// True when the network or update layer has something to show on the status LED
// that outranks anything Bluetooth has to say, in which case *out is filled in.
bool management_led_state(StatusLedState *out);
#else
inline const char *management_device_name(const char *fallback) { return fallback; }
inline RadioMode management_radio_mode() { return RADIO_MODE_BLUETOOTH; }
inline RadioMode management_stored_radio_mode() { return RADIO_MODE_BLUETOOTH; }
inline RadioMode management_next_mode() { return RADIO_MODE_BLUETOOTH; }
inline const char *management_mode_name(RadioMode) { return "Bluetooth"; }
inline void management_switch_mode(RadioMode) {}
inline void management_reboot() { ESP.restart(); }
inline bool management_store_display_brightness(uint8_t) { return false; }
inline void management_begin(BluetoothA2DPSink &) {}
inline void management_loop() {}
inline bool management_ap_running() { return false; }
inline void management_factory_reset() {}
inline void management_set_bt_active(bool) {}
inline void management_df_defaults(uint8_t *, uint8_t *, uint8_t *, uint8_t *,
                                   uint8_t *, bool *) {}
inline bool management_media_action(const char *, int) { return false; }
inline void management_store_audio() {}
inline bool management_update_busy() { return false; }
inline bool management_update_request(bool) { return false; }
struct ManagementUpdateStatus {
  char phase[16], message[128], latestVersion[40], releaseUrl[192];
  uint32_t done, total;
  bool available, busy;
};
inline void management_update_status(ManagementUpdateStatus *out) {
  if (out) *out = ManagementUpdateStatus{};
}
inline uint8_t management_voice_clip_for(const uint8_t *) { return 0xFF; }
inline void management_store_leds() {}
inline void management_flush_settings() {}
inline bool management_led_state(StatusLedState *) { return false; }
#endif
