#include "product.h"
#include "ota_guard.h"
/*
 * Bluetooth speaker: ESP32 WROOM-32D + PCM5102A I2S DAC + 0.91" OLED
 *
 * The ESP32 advertises itself as an A2DP sink. Pair a phone with it, hit play,
 * and the decoded stereo PCM is pushed out over I2S to the PCM5102A, which
 * drives the headphone jack.
 *
 * Built on https://github.com/pschatzmann/ESP32-A2DP, using the AudioTools
 * I2SStream output that the library documents.
 *
 * Three things here beyond a plain sink:
 *   - short tone melodies on connect / disconnect, played straight into the
 *     same I2S stream (see "melodies" below);
 *   - a linear, soft-clipped volume path, because the library's stock
 *     exponential curve throws away most of the level (see "loudness" below);
 *   - a 128x32 OLED showing the track, the phone, the volume, a clock and a
 *     live spectrum analyser (see ui.h -- all of it in its own task, off the
 *     audio path).
 *
 * Wiring (PCM5102A breakout -> ESP32):
 *   VIN  -> 5V (VIN/USB pin; the module regulates down to 3.3V)
 *   GND  -> GND
 *   BCK  -> GPIO26
 *   DIN  -> GPIO23   (not GPIO22 -- that is I2C SCL, see below)
 *   LCK  -> GPIO25
 *   SCK  -> GND      (mandatory: tells the PCM5102A to use its internal PLL)
 *   FMT  -> GND      (standard I2S framing)
 *   XMT  -> 3.3V     (un-mute; most breakouts already pull this high)
 *   FLT / DEMP -> GND
 *
 * Wiring (0.91" SSD1306 OLED -> ESP32):
 *   VCC  -> 3.3V     (these modules have no regulator; 5V kills them)
 *   GND  -> GND
 *   SDA  -> GPIO21
 *   SCL  -> GPIO22
 *
 * I2C gets the canonical 21/22 pair, which is what the modules are labelled for,
 * and I2S data moves to GPIO23 to make room. Two signals cannot share a pin.
 *
 * Wiring (DS3231 RTC -> ESP32), optional and on the same bus:
 *   VCC  -> 3.3V     GND -> GND
 *   SDA  -> GPIO21   SCL -> GPIO22    (in parallel with the OLED; 0x68 vs 0x3C)
 *
 * Both are optional: if nothing answers on the I2C bus the UI switches itself
 * off at boot, the clock falls back to network/serial/build time, and everything
 * else behaves as it did before.
 *
 * Two blocks of optional hardware live in hw_config.h rather than here, because
 * they are pure wiring and the list is long: a DFPlayer Mini (a radio mode of
 * its own, in which the audio comes off a microSD card or a USB stick instead
 * of over the air) and a battery gauge. Both are absent-tolerant in the same way
 * the display is -- no module on the UART reports itself offline, no divider on
 * the ADC reports no battery, and nothing else changes.
 *
 * One thing about the DFPlayer is worth knowing before wiring it: it produces
 * *analog* audio on its own DAC pins, so it does not feed the PCM5102A. It joins
 * the chain at the output jack through a passive summing network, which is safe
 * because the modes are mutually exclusive and only one source is ever running.
 * The full wiring is in hw_config.h.
 *
 */

#include <atomic>
#include <WiFi.h>
#include <esp_gap_bt_api.h>
#include <esp_system.h>

#include "AudioTools.h"
#include "app_config.h"
#include "alarm_clock.h"
#include "audio_eq.h"
#include "board_caps.h"
#include "heap_guard.h"
#include "audio_probe.h"
#include "battery.h"
#include "df_player.h"
#include "diagnostics.h"
#include "dlna.h"
#include "hw_config.h"
#include "leds.h"
#include "home_assistant.h"
#include "management.h"
#include "net_radio.h"
#include "telemetry.h"
#include "voice.h"
#include "player_state.h"
#include "power.h"
#include "soft_clock.h"
#include "status_led.h"
#include "ui.h"
#include "ui_config.h"

// ---------------------------------------------------------------- config ----
/*
 * The Arduino loop task's stack, raised from the core's 8 kB default.
 *
 * loop() in this firmware is not a small function calling a small function. It
 * services the factory-reset poll, the mode switch, the melodies, the spoken
 * announcements, the battery gauge, the power policy, the status LED, the
 * clock, the web server, the DFPlayer, the radio, the UPnP renderer, the alarms
 * and the telemetry -- and the deepest of those decide the requirement for all
 * of them.
 *
 * 8 kB was enough until the renderer arrived, and then it was not: a UPnP
 * controller's SOAP request nests a request parser under a handler under a
 * response writer, and the board answered with
 *
 *     Guru Meditation Error: Core 1 panic'ed (Unhandled debug exception).
 *     Debug exception reason: Stack canary watchpoint triggered (loopTask)
 *
 * The buffers that caused it are in external RAM now -- see the Scratch note in
 * dlna.cpp, which is the actual fix. This is the margin behind it, because a
 * stack that is exactly large enough is the same shape of problem as an IRAM
 * segment with 684 bytes free, and this project has already had one of those.
 *
 * 12 kB costs 4 kB of internal DRAM, which both targets have. `diag` prints the
 * high-water mark for this task under "task stacks"; if it ever approaches
 * zero, the answer is to find what is deep rather than to raise this again.
 */
SET_LOOP_TASK_STACK_SIZE(12288);

static const char *DEVICE_NAME = APP_NAME;

/*
 * The pin map, and the compile-time check over the whole of it.
 *
 * pin_check.h holds the I2S pins and the status LED -- they used to be local
 * constants here, which meant nothing else in the build could see them to check
 * them against -- and asserts every GPIO in the firmware against the classic
 * ESP32's restrictions and against each other. It emits no code and costs no
 * flash; a clash or an impossible pin is a build error that names both ends.
 *
 * Everything stays overridable from build_flags exactly as before:
 *
 *     build_flags = -DPIN_MAP_I2S_DOUT=19 -DPIN_STATUS_LED=-1
 *
 * The status LED is what status_led.h drives as a real indicator: a distinct
 * blink pattern per state, plus one-shot blips for events.
 */
#include "pin_check.h"

static const int PIN_I2S_BCLK = PIN_MAP_I2S_BCLK;
static const int PIN_I2S_LRCK = PIN_MAP_I2S_LRCK;
static const int PIN_I2S_DOUT = PIN_MAP_I2S_DOUT;

// Bluetooth "Audio/Video" minor device class 0x05, Loudspeaker. The IDF header
// only names the major classes, so this one is spelled out.
static const uint8_t BT_COD_MINOR_LOUDSPEAKER = 0x05;

static const int SAMPLE_RATE = 44100;  // A2DP/SBC is 44.1 kHz in practice


// Starting point for the software volume, 0..127. The phone overrides it over
// AVRCP as soon as it connects. Kept at maximum: with the linear curve below,
// 127 means "pass the stream through untouched", which leaves all attenuation
// to the phone's own slider where you can actually see what you are doing.
static const uint8_t START_VOLUME = 127;

// Extra gain on top of the volume setting, for when the phone is already at
// maximum and it is still not loud enough. A stream at full scale has no
// digital headroom left, so anything above 1.0 is bought with soft clipping:
//   1.0  bit-perfect, no shaping at all
//   1.5  ~+3.5 dB, peaks rounded into the ceiling (default)
//   2.0  ~+6 dB, audibly squashed on loud material
// If you hear distortion only on loud passages, this is the knob to lower.
static const float OUTPUT_GAIN = 1.5f;

// Peak amplitude of the melodies, 0..32767. A sine at this level is about as
// loud as music peaking at the same number, so a third of full scale is already
// prominent without being startling in headphones.
static const int16_t MELODY_AMPLITUDE = 11000;

I2SStream i2s;

/*
 * Shared I2S setup.
 *
 * On IDF 5 AudioTools does NOT pass buffer_count/buffer_size to the driver
 * directly -- it multiplies them and divides by the frame size to derive
 * `dma_frame_num`, while `dma_desc_num` stays at the IDF default of 6:
 *
 *     dma_frame_num = (buffer_size * buffer_count) / (bits/8 * channels)
 *
 * IDF caps one DMA descriptor at 4092 bytes, so buffer_size * buffer_count
 * must stay <= 4092 or i2s_new_channel() rejects the config and you get no
 * sound at all. The defaults below (6 x 512 = 3072 B -> 768 frames/descriptor,
 * 6 descriptors, ~104 ms total) already carry plenty of slack for A2DP jitter;
 * they are spelled out here so the ceiling is visible if you want to tune.
 *
 * use_apll derives the bit clock from the audio PLL so 44.1 kHz is exact
 * rather than a fractional approximation. Set false if an unusual sample rate
 * produces silence.
 */
static I2SConfig make_i2s_config() {
  auto cfg = i2s.defaultConfig(TX_MODE);
  cfg.pin_bck = PIN_I2S_BCLK;
  cfg.pin_ws = PIN_I2S_LRCK;
  cfg.pin_data = PIN_I2S_DOUT;
  cfg.pin_mck = -1;  // PCM5102A SCK is tied to GND instead
  cfg.sample_rate = SAMPLE_RATE;
  cfg.channels = 2;
  cfg.bits_per_sample = 16;
  cfg.i2s_format = I2S_STD_FORMAT;
  // AudioTools uses six DMA descriptors, each holding buffer_count * buffer_size
  // bytes. The WROOM reserves 9 KiB for stack/heap activity by using 52 ms of
  // DMA at 44.1 kHz. Keep the longer jitter margin on WROVER in Bluetooth mode.
  const bool network_mode = radio_mode_has_wifi(management_stored_radio_mode());
  cfg.buffer_count = (BOARD_IS_WROOM || network_mode) ? 3 : 6;
  cfg.buffer_size = 512;
  cfg.use_apll = true;
  cfg.auto_clear = true;   // emit silence on underrun, never replay a stale buffer
  return cfg;
}

// --------------------------------------------------------------- console ----
/*
 * A one-line serial console, polled from loop().
 *
 * It exists mainly so the clock can be set without a network or an RTC, but it
 * is also the easiest way to poke at the display while it is running. Reading
 * from Serial in loop() is safe; printing from a Bluetooth callback is not, and
 * that rule is what the rest of this file is organised around.
 */
/*
 * The interactive console.
 *
 * Compiled out of a release build, and with it every *_command() handler in the
 * firmware: each loses its only caller here, and an unused static function is
 * dropped by the compiler before the linker is even asked. ui_command() is the
 * one exception -- the dashboard's display controls call it -- and it stays
 * either way.
 */
#if CONSOLE_ENABLED
static void print_help() {
  LOGLN(F(
      "commands:\n"
      "  time                      show the clock and where it came from\n"
      "  time 14:30[:00]           set the time (today)\n"
      "  time 2026-08-18 14:30     set date and time\n"
      "  date 2026-08-18           set the date\n"
      "  next                      next display screen\n"
      "  screen 0..7               hold one screen (0 now playing, 1 spectrum,\n"
      "                            2 VU, 3 scope, 4 waterfall, 5 radio,\n"
      "                            6 clock, 7 info)\n"
      "  auto                      resume the screen carousel\n"
      "  bright 0..255             fix the contrast (0 = automatic)\n"
      "  ui                        display status\n"
      "  radio                     current mode and radio state\n"
      "  mode                      next radio mode, reboots\n"
      "  bt                        switch to Bluetooth only mode, reboots\n"
      "  wifi                      switch to Wi-Fi only mode, reboots\n"
      "  sd                        switch to DFPlayer mode, reboots\n"
      "  pair                      force Bluetooth discoverable again\n"
      "  df                        DFPlayer status ('df' alone lists its\n"
      "                            own commands: play, folder, source, eq,\n"
      "                            loop, io1, key1, led, reset, ...)\n"
      "  bat                       battery voltage, percentage and state\n"
      "  station                   internet radio status and the favourites\n"
      "  station <n>|<url>         play a favourite, or any stream address\n"
      "  station stop|next|prev    transport for the network player\n"
      "  eq                        the five-band equaliser ('eq' alone shows it;\n"
      "                            eq music|voice|bass|night|flat, eq <band> <dB>)\n"
      "  say                       announcements: settings and every clip in\n"
      "                            this firmware ('say <id>' plays one)\n"
      "  alarm                     alarms and the next one due\n"
      "  alarm off|snooze|test<n>  stop, snooze, or fire one now\n"
      "  sleep <minutes>           start the sleep timer ('sleep off' cancels)\n"
      "  graph                     voltage, temperature and heap as sparklines\n"
      "  mqtt                      Home Assistant connection state\n"
      "  bat calib <volts>         trim the gauge to a meter reading\n"
      "  leds                      WS2812 ring status ('leds' alone lists its\n"
      "                            own commands: on, off, fx, list, color,\n"
      "                            bright, speed, react)\n"
      "  diag                      full report: reset reason, heap, task stacks,\n"
      "                            what was detected, link counters, partitions\n"
      "  help"));
}
#endif  // CONSOLE_ENABLED

// Defined below, once the Bluetooth sink exists.
static bool radio_command(const char *line);

#if CONSOLE_ENABLED
static void poll_console() {
  // Sized for "station <url>": the radio accepts addresses up to
  // RADIO_PLAY_URL_MAX, and a UPnP media server's URL with its query string
  // did not fit the 64 bytes this used to be.
  static char buf[RADIO_PLAY_URL_MAX + 16];
  static uint16_t len;

  while (Serial.available()) {
    const char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c != '\n') {
      if (len + 1 < sizeof(buf)) buf[len++] = c;
      continue;
    }
    buf[len] = 0;
    len = 0;
    if (buf[0] == 0) continue;

    ui_wake();
    if (soft_clock_command(buf)) continue;
    if (ui_command(buf)) continue;
    if (radio_command(buf)) continue;
    // Before battery_command(): "bat" is a prefix of nothing here, but "df" and
    // "bt" are one letter apart and radio_command() owns "bt", so the order of
    // these three is what keeps them from shadowing each other.
    if (df_player_command(buf)) continue;
    if (battery_command(buf)) continue;
    // "station" rather than "radio": radio_command() above already owns "radio"
    // for the mode switch, and one word cannot mean both.
    if (net_radio_command(buf)) continue;
    if (dlna_command(buf)) continue;
    if (alarm_command(buf)) continue;
    if (telemetry_command(buf)) continue;
    if (ha_command(buf)) continue;
    if (voice_command(buf)) continue;
    // Persisted for the same reason the lighting below is: a curve set over the
    // console is a setting, not a live experiment.
    if (audio_eq_command(buf)) {
      management_store_audio();
      continue;
    }
    // Persisted straight away: a colour set over the console is a setting
    // like any other, and losing it at the next reboot would be a surprise.
    if (leds_command(buf)) {
      management_store_leds();
      continue;
    }
    // Last of the handlers, because "diag" is a whole word nothing else claims
    // and because the report is long enough that a mistyped command reaching it
    // by accident would be a nuisance.
    if (diagnostics_command(buf)) continue;
    if (strcmp(buf, "help") == 0 || strcmp(buf, "?") == 0) {
      print_help();
      continue;
    }
    LOGF("[console] unknown: %s (try 'help')\n", buf);
  }
}
#else
static void poll_console() {}
#endif  // CONSOLE_ENABLED

#include "BluetoothA2DPSink.h"

// -------------------------------------------------------------- loudness ----
/*
 * Why the stock sink sounds quiet.
 *
 * ESP32-A2DP scales every sample before it reaches the DAC, and its default
 * curve (A2DPDefaultVolumeControl) is exponential. The phone does not attenuate
 * the stream itself -- with AVRCP absolute volume it forwards its slider
 * position and expects the sink to do the work -- so that curve *is* the volume
 * you get. A phone at half slider (64/127) lands on factor 489/4096, about
 * -18 dB, before the PCM5102A ever sees a sample.
 *
 * This control replaces the curve with a linear one: amplitude tracks the
 * slider, so half slider is -6 dB rather than -18 dB. That alone is worth
 * ~12 dB at normal listening settings.
 *
 * OUTPUT_GAIN is folded into the same factor, so boosting costs nothing extra
 * in the audio path. Since a full-scale stream has no headroom, samples pushed
 * past the ceiling are rounded off by a quadratic knee rather than clamped flat
 * -- the difference between a limiter and a square wave. Below the knee, and
 * whenever the resulting factor is <= 1.0, samples pass through untouched.
 *
 * This runs per sample on the Bluetooth task, hence integer-only.
 */
class LoudVolumeControl : public A2DPVolumeControl {
 public:
  void update_audio_data(Frame *data, uint16_t frameCount) override {
    if (data == nullptr) return;
    const int32_t gain = gain_.load(std::memory_order_relaxed);
    for (uint16_t i = 0; i < frameCount; i++) {
      data[i].channel1 = shape(data[i].channel1, gain);
      data[i].channel2 = shape(data[i].channel2, gain);
    }

    /*
     * The tone stack and the announcements, in that order, and both after the
     * volume shaping above.
     *
     * After, because both are defined relative to what the owner is actually
     * hearing: an equaliser applied before the volume control would have its
     * headroom eaten by a slider it cannot see, and an announcement mixed in
     * before it would be attenuated along with the music it is supposed to be
     * heard over.
     *
     * A Frame is two int16s and the array is contiguous, so it is already the
     * interleaved stereo buffer both of these want; the cast is a
     * reinterpretation and not a copy. Both return immediately when there is
     * nothing to do, which on this task is the common case and the reason they
     * can be called unconditionally.
     */
    int16_t *pcm = reinterpret_cast<int16_t *>(data);
    audio_eq_process(pcm, frameCount);
    product_dsp(pcm, frameCount);
    voice_mix(pcm, frameCount);

    // The display taps the stream here, after shaping, so the meters show what
    // actually leaves the DAC. It is a downmix and a store per sample pair and
    // nothing else -- see audio_probe.h for why that matters on this task.
    audio_probe_feed(data, frameCount);
  }

 protected:
  /// 0..127 used directly as the factor -> amplitude tracks the slider.
  void set_volume(uint8_t volume) override {
    volume = product_volume_limit(volume);
    gain_.store((int32_t)(volume * OUTPUT_GAIN + 0.5f), std::memory_order_relaxed);
    ps_set_volume(volume);  // and the UI gets to draw the popup
  }

 private:
  static constexpr int32_t UNITY = 128;
  std::atomic<int32_t> gain_{UNITY};
  static const int32_t CEILING = 32767;
  static const int32_t KNEE = 24576;           // 0.75 of full scale
  static const int32_t ROOM = CEILING - KNEE;  // width of the soft region

  static int16_t shape(int32_t sample, int32_t gain) {
    int32_t v = sample * gain / UNITY;

    // Not boosting? Then v cannot leave int16 range, so there is nothing to do.
    if (gain <= UNITY) return (int16_t)v;

    int32_t mag = v < 0 ? -v : v;
    if (mag > KNEE) {
      const int32_t over = mag - KNEE;
      // y = KNEE + x - x*x / 4R, which arrives at the ceiling flat at x = 2R.
      mag = (over >= 2 * ROOM) ? CEILING
                               : KNEE + over - (over * over) / (4 * ROOM);
      v = v < 0 ? -mag : mag;
    }
    return (int16_t)v;
  }
};

LoudVolumeControl volume_control;
class SpeakerSink : public BluetoothA2DPSink {
  // The display's longest metadata field is 64 bytes. Allow extra input for
  // UTF-8 and sanitisation while bounding memory queued by a connected player.
  static constexpr size_t MAX_METADATA_BYTES = 512;

 public:
  using BluetoothA2DPSink::BluetoothA2DPSink;

 protected:
  // Use the ESP-IDF metadata pointer only while its callback is active. The
  // dispatcher copies it into the same allocation as the event parameters.
  void app_alloc_meta_buffer(esp_avrc_ct_cb_param_t *) override {}

  bool app_work_dispatch(app_callback_t callback, uint16_t event,
                         void *params, int param_len) override {
    bt_app_msg_t msg{};
    msg.sig = BT_APP_SIG_WORK_DISPATCH;
    msg.event = event;
    msg.cb = callback;
    if (param_len == 0) return app_send_msg(&msg);
    if (!params || param_len < 0) return false;

    if (callback == ccall_av_hdl_avrc_tg_evt &&
        event == ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT) {
      // Carry the seven-bit value in the queue item itself. The BtAppT task
      // still processes it in order with AVRCP connection and notify events.
      msg.event = static_cast<esp_avrc_tg_cb_param_t *>(params)->set_abs_vol.volume & 0x7f;
      msg.cb = [](uint16_t volume, void *) {
        esp_avrc_tg_cb_param_t param{};
        param.set_abs_vol.volume = static_cast<uint8_t>(volume);
        ccall_av_hdl_avrc_tg_evt(ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT, &param);
      };
      return app_send_msg(&msg);
    }

    const bool metadata = callback == ccall_av_hdl_avrc_evt &&
                          event == ESP_AVRC_CT_METADATA_RSP_EVT;
    size_t text_len = 0;
    if (metadata) {
      const auto &response = static_cast<esp_avrc_ct_cb_param_t *>(params)->meta_rsp;
      if (!response.attr_text || response.attr_length < 0) return false;
      text_len = std::min(static_cast<size_t>(response.attr_length), MAX_METADATA_BYTES);
    }
    const size_t payload_len = static_cast<size_t>(param_len);
    msg.param = malloc(payload_len + (metadata ? text_len + 1 : 0));
    if (!msg.param) return false;
    memcpy(msg.param, params, payload_len);
    if (metadata) {
      auto &response = static_cast<esp_avrc_ct_cb_param_t *>(msg.param)->meta_rsp;
      auto *text = static_cast<uint8_t *>(msg.param) + payload_len;
      memcpy(text, response.attr_text, text_len);
      text[text_len] = 0;
      response.attr_text = text;
    }
    if (app_send_msg(&msg)) return true;
    free(msg.param);
    return false;
  }

  void av_hdl_avrc_evt(uint16_t event, void *params) override {
    if (event == ESP_AVRC_CT_METADATA_RSP_EVT) {
      const auto &response = static_cast<esp_avrc_ct_cb_param_t *>(params)->meta_rsp;
      // BtAppT frees the message and its trailing text together.
      if (avrc_metadata_callback) {
        avrc_metadata_callback(response.attr_id, response.attr_text);
      }
      return;
    }
    BluetoothA2DPSink::av_hdl_avrc_evt(event, params);
  }

  void app_gap_callback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) override {
    // Discovery alone is not admission control: reject new pairing challenges
    // outside the physical pairing window, while stored bonds can reconnect.
    if (!product_pairing_allowed()) {
      if (event == ESP_BT_GAP_CFM_REQ_EVT) { esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, false); return; }
      if (event == ESP_BT_GAP_PIN_REQ_EVT) { esp_bt_pin_code_t pin{}; esp_bt_gap_pin_reply(param->pin_req.bda, false, 0, pin); return; }
      if (event == ESP_BT_GAP_KEY_REQ_EVT) { esp_bt_gap_ssp_passkey_reply(param->key_req.bda, false, 0); return; }
    }
    BluetoothA2DPSink::app_gap_callback(event, param);
  }
};
SpeakerSink a2dp_sink(i2s);

// -------------------------------------------------------------- melodies ----
/*
 * Tone sequences written straight into the same I2S stream the music uses.
 *
 * Two rules keep that safe:
 *
 *   1. Nothing is played from a Bluetooth callback. Those run in line with the
 *      audio path, and half a second of blocking I2S writes there would stall
 *      the decoder. A callback only sets `pending_melody`; loop() plays it.
 *   2. Nothing is played while a stream is actually running, or the Bluetooth
 *      task and the Arduino task would interleave samples into one I2S channel.
 *      On connect the phone has not pressed play yet, and after a disconnect
 *      there is nothing left to collide with, so in practice the melodies get
 *      the DAC to themselves.
 *
 * Each note fades in and out over a few milliseconds. Without that the waveform
 * starts and stops mid-cycle and every note edge clicks.
 */
struct Note {
  uint16_t freq;  // Hz, 0 = rest
  uint16_t ms;
};

// C5 E5 G5, rising -- "I'm here"
static const Note MELODY_CONNECT[] = {
    {523, 90}, {659, 90}, {784, 170}, {0, 40}};

// The same figure falling, G5 E5 C5 -- "gone"
static const Note MELODY_DISCONNECT[] = {
    {784, 90}, {659, 90}, {523, 190}, {0, 40}};

// Two blips -- the generic notification chime, played once the radio is up and
// the speaker is discoverable.
static const Note MELODY_NOTIFY[] = {
    {880, 70}, {0, 45}, {1175, 110}, {0, 40}};

enum MelodyId : uint8_t {
  MELODY_NONE = 0,
  MELODY_ID_CONNECT,
  MELODY_ID_DISCONNECT,
  MELODY_ID_NOTIFY,
};

// Written from the Bluetooth task, read from loop().
static volatile uint8_t pending_melody = MELODY_NONE;

// The sink is started from loop(), not setup(): see service_bluetooth_start().
static bool bt_started;
static uint32_t bt_started_at;
static bool bt_identity_applied;


// DFPlayer mode: see service_dfplayer(). One attempt, at the first loop, so the
// serial console is up to log into and the network bring-up is not held behind
// a card that takes a second to mount.
static bool df_started;
static bool df_autoplay_pending;

static const uint32_t TONE_CHUNK_FRAMES = 128;

static uint8_t melodyVolume = 40;
static void play_note(const Note &note) {
  static int16_t frames[TONE_CHUNK_FRAMES * 2];  // interleaved L/R

  const uint32_t total = (uint32_t)SAMPLE_RATE * note.ms / 1000;
  if (total == 0) return;
  const float toneGain = product_volume_limit(melodyVolume) / 127.0f;

  // ~4 ms of fade at each end, or half the note if it is shorter than that.
  uint32_t fade = SAMPLE_RATE / 250;
  if (fade > total / 2) fade = total / 2;

  const float step = TWO_PI * note.freq / SAMPLE_RATE;
  float phase = 0.0f;

  for (uint32_t done = 0; done < total;) {
    uint32_t n = total - done;
    if (n > TONE_CHUNK_FRAMES) n = TONE_CHUNK_FRAMES;

    for (uint32_t i = 0; i < n; i++) {
      int16_t sample = 0;
      if (note.freq != 0) {
        const uint32_t pos = done + i;
        float env = 1.0f;
        if (fade > 0) {
          if (pos < fade) {
            env = (float)pos / fade;
          } else if (total - pos < fade) {
            env = (float)(total - pos) / fade;
          }
        }
        sample = (int16_t)(sinf(phase) * MELODY_AMPLITUDE * env * toneGain);
        phase += step;
        if (phase >= TWO_PI) phase -= TWO_PI;
      }
      frames[2 * i] = sample;      // left
      frames[2 * i + 1] = sample;  // right
    }

    // The chimes are shown on the display too, which costs nothing here and
    // makes the connect animation move in time with the sound.
    audio_probe_feed((const Frame *)frames, (uint16_t)n);
    i2s.write((const uint8_t *)frames, n * 4);  // blocks until the DMA takes it
    // loop() is stalled for the length of the melody; keep the indicator alive.
    status_led_tick();
    done += n;
  }
}

static void play_melody(const Note *notes, size_t count) {
  for (size_t i = 0; i < count; i++) {
    play_note(notes[i]);
  }
}

/// True while some audio path is actively writing to the DAC. Two tasks writing
/// into one I2S channel interleaves their samples, so the melodies check this
/// before taking the DAC -- the A2DP rule in the comment above, extended to the
/// network player, which is a different task with exactly the same problem.
static bool dac_busy();

/*
 * Plays whatever the announcement queue is holding, straight into I2S.
 *
 * The mirror of voice_mix(): that one runs on an audio task and folds a clip
 * into a stream that is already flowing, and this one runs here, on the Arduino
 * task, for the case where nothing else is using the DAC at all. voice.cpp
 * decides between them -- whichever asks first owns the clip -- so this can be
 * called on every pass without checking anything but the DAC.
 *
 * Structured exactly like play_note() above, and for the same reasons: a
 * blocking I2S write is what paces it, the analyser is fed so the display moves
 * with the words, and the status LED is ticked because loop() is stalled for
 * the length of the clip.
 */
static void service_voice() {
  if (!voice_busy()) return;
  if (dac_busy()) return;

  static int16_t frames[TONE_CHUNK_FRAMES * 2];
  size_t written;
  /*
   * The DAC is asked about before every chunk, not just once at the top. A
   * stream that starts decoding halfway through an announcement takes the
   * channel at a higher priority on this core, and a write from here then
   * waits behind it -- for the next chunk, and the next, for as long as the
   * music lasts. So the moment the channel is spoken for, the clip is handed
   * to the mixer on the audio task, which finishes it ducked under the music.
   */
  while (!dac_busy() && (written = voice_render(frames, TONE_CHUNK_FRAMES)) > 0) {
    audio_probe_feed((const Frame *)frames, (uint16_t)written);
    i2s.write((const uint8_t *)frames, written * 4);
    status_led_tick();
  }
  if (dac_busy()) voice_yield_to_mixer();
}

/// Plays whatever a callback queued. Called from loop(), never from the
/// Bluetooth task.
static void service_melody() {
  const uint8_t id = pending_melody;
  if (id == MELODY_NONE) return;
  pending_melody = MELODY_NONE;

  // Music already flowing? Then another task owns the I2S channel.
  if (dac_busy()) return;

  switch (id) {
    case MELODY_ID_CONNECT:
      LOGLN("[bt] connected");
      play_melody(MELODY_CONNECT,
                  sizeof(MELODY_CONNECT) / sizeof(MELODY_CONNECT[0]));
      break;
    case MELODY_ID_DISCONNECT:
      LOGLN("[bt] disconnected");
      play_melody(MELODY_DISCONNECT,
                  sizeof(MELODY_DISCONNECT) / sizeof(MELODY_DISCONNECT[0]));
      break;
    case MELODY_ID_NOTIFY:
      play_melody(MELODY_NOTIFY,
                  sizeof(MELODY_NOTIFY) / sizeof(MELODY_NOTIFY[0]));
      break;
    default:
      break;
  }
}

// ------------------------------------------------------------- callbacks ----
// Callbacks run on the Bluetooth task, in line with the audio path. Keep them
// short and never print from them at any volume -- a blocking Serial write here
// starves the I2S writer and you hear it. Queue the melody, hand the fact to
// player_state (which never blocks, by construction), return, and let loop()
// and the UI task do the slow parts.

void on_connection_state_changed(esp_a2d_connection_state_t state, void *) {
  switch (state) {
    case ESP_A2D_CONNECTION_STATE_CONNECTED:
      status_led_blip(2);
      ps_set_connection(true, *a2dp_sink.get_current_peer_address());
      pending_melody = MELODY_ID_CONNECT;
      break;
    case ESP_A2D_CONNECTION_STATE_DISCONNECTED:
      status_led_blip(3);
      ps_set_connection(false, nullptr);
      pending_melody = MELODY_ID_DISCONNECT;
      break;
    default:  // CONNECTING / DISCONNECTING: nothing to announce yet
      break;
  }
}

void on_audio_state_changed(esp_a2d_audio_state_t state, void *) {
  ps_set_streaming(state == ESP_A2D_AUDIO_STATE_STARTED);
}

/// Title, artist, album, genre, track number, duration. Parsed and stored by
/// player_state; nothing is printed here (see the note above), loop() logs the
/// changes instead.
void on_avrc_metadata(uint8_t id, const uint8_t *text) {
  ps_set_metadata(id, text);
}

void on_avrc_connection_state(bool connected) { ps_set_avrc(connected); }

void on_avrc_playstatus(esp_avrc_playback_stat_t playback) {
  switch (playback) {
    case ESP_AVRC_PLAYBACK_PLAYING: ps_set_playback(PS_PLAYING); break;
    case ESP_AVRC_PLAYBACK_PAUSED: ps_set_playback(PS_PAUSED); break;
    case ESP_AVRC_PLAYBACK_FWD_SEEK:
    case ESP_AVRC_PLAYBACK_REV_SEEK: ps_set_playback(PS_SEEKING); break;
    default: ps_set_playback(PS_STOPPED); break;
  }
}

/// Position in ms, once a second (see the notif_interval below). The progress
/// bar interpolates between these.
void on_avrc_play_pos(uint32_t pos_ms) { ps_set_position(pos_ms); }

void on_avrc_track_change(uint8_t *) {
  ps_new_track();
  status_led_blip(1);
}

void on_peer_name(char *name) { ps_set_peer_name(name); }

void on_sample_rate(uint16_t rate) { ps_set_sample_rate(rate); }

/// Management selects battery, update, network-stream and network setup states.
/// Otherwise show the local source. status_led_tick() drives the chosen pattern.
static void update_status_led() {
  StatusLedState state;
  if (!management_led_state(&state)) {
    if (radio_mode_has_dfplayer(management_radio_mode())) {
      /*
       * The DFPlayer reuses the same vocabulary as the two radio sources --
       * solid means audio is flowing, a lone flash means up and waiting -- with
       * one addition it genuinely needs: a module with no card in it, or with
       * its card mounted on a computer, is a state the other sources have no
       * equivalent of and the one thing you would actually go and fix.
       */
      // update_status_led() runs every loop and the snapshot takes a mutex, so
      // it is cached: none of these states is worth re-deciding at 100 Hz, and
      // the pattern itself only advances every 125 ms.
      // Only replaced when the read succeeded: a timed-out snapshot comes back
      // zero-filled, which reads as an offline module, and one busy mutex would
      // otherwise flash the fault pattern for a fifth of a second.
      static DfStatus d;
      static uint32_t d_at;
      if (d_at == 0 || millis() - d_at >= 200) {
        DfStatus fresh;
        if (df_player_snapshot(&fresh)) {
          d = fresh;
          d_at = millis() | 1;
        }
      }
      if (!df_started) state = LED_BOOT;
      // Standby before the offline test: a sleeping module answers nothing on
      // purpose, and the fault pattern is for things that went wrong.
      else if (d.asleep) state = LED_IDLE;
      else if (!d.online) state = LED_FAULT;
      else if (d.pcLink) state = LED_NO_MEDIA;
      else if (d.source == DF_SRC_SD && !d.sdPresent) state = LED_NO_MEDIA;
      else if (d.source == DF_SRC_USB && !d.usbPresent) state = LED_NO_MEDIA;
      else if (d.state == DF_PAUSED) state = LED_PAUSED;
      else if (d.busy) state = LED_BT_STREAMING;
      else state = LED_IDLE;
    } else if (!bt_started) {
      state = LED_BOOT;
    } else if (a2dp_sink.get_audio_state() == ESP_A2D_AUDIO_STATE_STARTED) {
      state = LED_BT_STREAMING;
    } else if (a2dp_sink.is_connected()) {
      state = LED_BT_CONNECTED;
    } else {
      state = LED_IDLE;
    }
  }
  status_led_state(state);
  status_led_tick();
}

static bool dac_busy() {
  if (a2dp_sink.get_audio_state() == ESP_A2D_AUDIO_STATE_STARTED) return true;
  /*
   * The network player is a different task writing into the same I2S channel,
   * which is the one case where a melody would not merely talk over the music
   * but interleave samples with it. The comment above this function has always
   * said so; this is the line that makes it true.
   */
  if (net_radio_owns_dac()) return true;
  /*
   * The DFPlayer does not share the I2S channel -- its audio is analog and joins
   * further downstream -- so a melody here cannot interleave samples with it the
   * way it could with A2DP. It can still talk over it, because both land on the
   * same jack, and that is reason enough: the chimes exist to be noticed, not to
   * be played on top of a song.
   */
  return df_player_active();
}

/*
 * The three things alarm_clock.cpp cannot reach on its own.
 *
 * The alarm needs to set the volume of whatever source is live, to make a noise
 * with no source at all, and to stop again. The first is management.cpp's
 * business because only it knows which source this mode is running; the other
 * two are here because the melodies and the I2S channel are.
 */
static void alarm_set_volume(uint8_t volume127) {
  melodyVolume = product_volume_limit(volume127);
  management_media_action("volume", volume127);
}

/*
 * The alarm chime.
 *
 * A repeating figure rather than the three-note melodies above: those are
 * acknowledgements, meant to be noticed and then over, and an alarm has the
 * opposite job. It is left to loop() to repeat, so it can be interrupted
 * between figures rather than only after all of it -- pressing dismiss should
 * stop the sound now, not in two seconds.
 */
static bool alarm_chime_active;

static bool alarm_chime(bool start) {
  alarm_chime_active = start;
  return true;
}

static void service_alarm_chime() {
  if (!alarm_chime_active) return;
  if (dac_busy() || voice_busy()) return;

  // Two rising thirds and a rest, at about one figure a second.
  static const Note CHIME[] = {{880, 140}, {1109, 140}, {0, 90},
                               {880, 140}, {1109, 260}, {0, 420}};
  for (const Note &note : CHIME) {
    if (!alarm_chime_active) break;  // dismissed mid-figure
    play_note(note);
  }
}

static void alarm_stop_audio() {
  product_noise_stop();
  net_radio_stop();
  alarm_chime_active = false;
  management_media_action("pause", 0);
}

/// Radio state and the mode switch, from the serial console. Handy precisely
/// when the access point is unreachable and the dashboard therefore is too.
static bool radio_command(const char *line) {
  if (strcmp(line, "radio") == 0) {
    const RadioMode mode = management_radio_mode();
    LOGF("[radio] mode %s", management_mode_name(mode));
    // Both halves are reported when both are running, so "wifi is up but no
    // phone can find me" is one line rather than a guess.
    if (radio_mode_has_wifi(mode)) {
      const bool sta = WiFi.status() == WL_CONNECTED;
      LOGF(" | wifi %s", sta ? WiFi.SSID().c_str() : "disconnected");
      if (sta) {
        LOGF(" %s rssi %d", WiFi.localIP().toString().c_str(),
                      (int)WiFi.RSSI());
      }
      LOGF(" | ap %s", management_ap_running() ? "up" : "down");
      if (management_ap_running()) {
        LOGF(" %s ch %d clients %u", WiFi.softAPIP().toString().c_str(),
                      WiFi.channel(), WiFi.softAPgetStationNum());
      }
    }
    if (radio_mode_has_a2dp(mode)) {
      LOGF(" | bt %s", !bt_started                ? "starting"
                                : a2dp_sink.is_connected() ? "connected"
                                : bt_identity_applied      ? "discoverable"
                                                           : "starting");
    }
    if (radio_mode_has_dfplayer(mode)) {
      DfStatus d;
      // A failed snapshot is zero-filled; printing it would say "OFFLINE (check
      // TX/RX)" about a module that is answering, in the command somebody types
      // precisely to find out whether it is.
      const bool fresh = df_player_snapshot(&d);
      LOGF(" | df %s", !fresh             ? "status unreadable"
                                : !df_started      ? "starting"
                                : d.asleep         ? "standby"
                                : !d.online        ? "OFFLINE (check TX/RX)"
                                : d.busy           ? "playing"
                                : d.state == DF_PAUSED ? "paused"
                                                   : "idle");
      if (fresh) {
        LOGF(" %s", df_source_name(d.source));
        if (d.totalTracks) {
          LOGF(" %u/%u", (unsigned)d.track, (unsigned)d.totalTracks);
        }
      }
      if (fresh && d.pcLink) LOGP(" | card on a computer");
      if (fresh && d.error[0]) LOGF(" | %s", d.error);
    }
    if (battery_present()) {
      LOGF(" | bat %u%% %s", (unsigned)battery_percent(),
                    battery_state_name(battery_state()));
    }
    LOGF(" | heap %u\n", (unsigned)ESP.getFreeHeap());
    return true;
  }
  if (strcmp(line, "mode") == 0) {
    management_switch_mode(management_next_mode());  // does not return
    return true;
  }
  if (strcmp(line, "bt") == 0) {
    management_switch_mode(RADIO_MODE_BLUETOOTH);  // does not return
    return true;
  }
  if (strcmp(line, "wifi") == 0) {
    management_switch_mode(RADIO_MODE_MANAGEMENT);  // does not return
    return true;
  }
  if (strcmp(line, "sd") == 0 || strcmp(line, "dfplayer") == 0) {
    management_switch_mode(RADIO_MODE_DFPLAYER);  // does not return
    return true;
  }
  if (strcmp(line, "pair") == 0) {
    if (radio_mode_has_dfplayer(management_radio_mode())) {
      LOGLN("[bt] DFPlayer mode has no Bluetooth at all -- the whole "
                     "controller is released at boot. Type 'bt' for Bluetooth "
                     "mode.");
    } else if (!radio_mode_has_a2dp(management_radio_mode())) {
      LOGLN("[bt] Wi-Fi mode; type 'bt' to start Bluetooth");
    } else if (!bt_started) {
      LOGLN("[bt] still starting");
    } else if (a2dp_sink.is_connected()) {
      LOGLN("[bt] a phone is already connected; disconnect it first");
    } else {
      a2dp_sink.set_discoverability(product_pairing_allowed() ? ESP_BT_GENERAL_DISCOVERABLE : ESP_BT_NON_DISCOVERABLE);
      LOGLN("[bt] discoverable now");
    }
    return true;
  }
  return false;
}

/// The serial log the README documents. Driven from loop() by watching the
/// shared state change, precisely so that no printing happens in a callback.
static void log_state_changes() {
  static uint32_t seen_track_seq;
  static bool seen_connected;
  static char seen_peer[PS_NAME_MAX];

  PlayerInfo s;
  ps_snapshot(&s);

  if (s.connected != seen_connected) {
    seen_connected = s.connected;
    seen_peer[0] = 0;
    /*
     * Announced from here rather than from the A2DP callback that raised the
     * flag, for the same reason the melody is: that callback runs in line with
     * the audio path, and the device-name lookup below reads a string out of
     * the settings. Neither belongs on that task.
     */
    if (!s.connected) voice_say(VOICE_BT_DISCONNECTED, VOICE_CAT_CONNECTION);
  }
  if (s.connected && s.peer[0] && strcmp(s.peer, seen_peer) != 0) {
    strncpy(seen_peer, s.peer, sizeof(seen_peer) - 1);
    seen_peer[sizeof(seen_peer) - 1] = 0;
    // The tag says where this came from. In Wi-Fi mode "peer" is the radio
    // station's own name, and calling that a Bluetooth peer sent at least one
    // person hunting for a phone that was not there.
    LOGF("[%s] %s: %s\n", s.source == PS_SRC_RADIO ? "radio" : "bt",
         s.source == PS_SRC_RADIO ? "station" : "peer", seen_peer);

    /*
     * "Connected", or the clip somebody recorded for this particular phone.
     *
     * The speaker cannot synthesise a name it has never heard, so the phrase
     * file gets the name instead: add a line, regenerate, and map the phone's
     * Bluetooth address to it on the Sound page. Waiting for the peer *name*
     * rather than announcing on the connection event is deliberate -- the
     * address is known immediately but the name arrives a moment later, and
     * announcing twice would be worse than announcing a beat late.
     */
    const uint8_t mapped = management_voice_clip_for(s.peer_addr);
    if (mapped < voice_clip_count()) {
      voice_say_index(mapped, VOICE_CAT_CONNECTION);
    } else {
      voice_say(VOICE_BT_CONNECTED, VOICE_CAT_CONNECTION);
    }
  }
  /*
   * The battery, on transitions only.
   *
   * The percentage moves all the time and logging it would drown everything
   * else, but the four moments that matter -- charger on, charger off, low,
   * critical -- are exactly the ones somebody reading the log later wants
   * timestamped, and they are also the ones nobody is watching the dashboard
   * for when they happen.
   */
  {
    static BatteryState seen_battery = BAT_UNKNOWN;
    static bool seen_any;
    const BatteryState now_state = battery_state();
    if (!seen_any || now_state != seen_battery) {
      seen_any = true;
      seen_battery = now_state;
      if (battery_present()) {
        BatteryStatus b;
        battery_snapshot(&b);
        LOGF("[bat] %s: %u%% (%.2f V)\n", battery_state_name(now_state),
                      (unsigned)b.percent, b.volts);
        /*
         * The one announcement that earns interrupting music for.
         *
         * A speaker on battery has no other way to tell you it is about to stop
         * -- the display may be blanked, the dashboard is not open, and in
         * Bluetooth mode there is no dashboard at all. Only the transition is
         * announced, so a cell sitting at the low threshold says it once rather
         * than every time the reading wobbles across the line.
         */
        switch (now_state) {
          case BAT_CRITICAL:
            voice_say(VOICE_BATTERY_CRITICAL, VOICE_CAT_BATTERY);
            break;
          case BAT_LOW:
            voice_say(VOICE_BATTERY_LOW, VOICE_CAT_BATTERY);
            break;
          case BAT_CHARGING:
            voice_say(VOICE_BATTERY_CHARGING, VOICE_CAT_BATTERY);
            break;
          case BAT_FULL:
            voice_say(VOICE_BATTERY_FULL, VOICE_CAT_BATTERY);
            break;
          default:
            break;
        }
      }
    }
  }

  if (s.track_seq != seen_track_seq) {
    seen_track_seq = s.track_seq;
    // The tag says where the metadata came from: AVRCP off a phone, or the
    // module's own folder listing. Worth the two characters when the question
    // being asked of the log is usually "is the source sending me anything at
    // all".
    const char *tag = s.source == PS_SRC_DFPLAYER ? "df" : "avrc";

    if (s.title[0]) {
      if (s.artist[0]) {
        LOGF("[%s] %s - %s\n", tag, s.artist, s.title);
      } else {
        LOGF("[%s] title: %s\n", tag, s.title);
      }
    }
  }
}

/// Completes a factory reset the BOOT button asked for.
///
/// The wipe itself is management's, but the reboot has to happen here and only
/// once the button is up: GPIO0 is the download-mode strap, and restarting
/// while it is still held drops the chip into the ROM serial bootloader, where
/// it looks bricked.
/// The BOOT button when there is no panel to draw the countdown on. ui.cpp owns
/// the button whenever a display was found; this is the fallback so a speaker
/// built without one is still resettable. Same hold time, LED instead of digits.
static bool poll_reset_button_headless() {
  if (PIN_UI_BUTTON < 0 || ui_present()) return false;

  static uint32_t since;
  static bool announced;
  static bool mode_armed;
  const bool down = digitalRead(PIN_UI_BUTTON) == LOW;

  if (!down) {
    // Released between the mode tier and the reset tier: switch. There is no
    // panel to show a "press again to confirm" offer on, so the hold itself is
    // the confirmation -- three seconds is already a deliberate act.
    const bool switch_now = mode_armed;
    since = 0;
    announced = false;
    mode_armed = false;
    if (switch_now) management_switch_mode(management_next_mode());
    return false;
  }
  if (!since) {
    since = millis();
    return false;
  }

  const uint32_t held = millis() - since;
  if (held >= UI_BTN_MODE_MS && !mode_armed) {
    mode_armed = true;
    LOGF("[mode] release BOOT to switch to %s mode, or keep holding "
                  "to factory reset\n",
                  management_mode_name(management_next_mode()));
    status_led_blip(2);
  }
  if (held < UI_BTN_RESET_ARM_MS) return false;
  mode_armed = false;  // past the mode tier now; releasing must not switch
  if (!announced) {
    announced = true;
    LOGLN("[reset] keep holding BOOT to wipe settings and pairings");
  }
  status_led_state(LED_FAULT);
  if (held < (uint32_t)UI_BTN_RESET_ARM_MS + UI_BTN_RESET_COUNT_MS) return false;
  since = 0;
  return true;
}

static void service_factory_reset() {
  if (!ui_take_factory_reset_request() && !poll_reset_button_headless()) return;

  LOGLN("[reset] BOOT held through the countdown; clearing everything");
  management_factory_reset();

  while (PIN_UI_BUTTON >= 0 && digitalRead(PIN_UI_BUTTON) == LOW) {
    status_led_state(LED_UPDATING);
    status_led_tick();
    delay(10);
  }
  delay(300);  // let the OLED land on the message before the panel goes dark
  ESP.restart();
}

/// Names the device properly, once the stack is actually up.
///
/// a2dp_sink.start() only queues the bring-up: esp_a2d_sink_init() and the
/// first esp_bt_gap_set_scan_mode() run later, on the library's own work task.
/// esp_bt_gap_set_cod() has to come after that -- the IDF header is explicit
/// that a class of device written before the profiles register gets
/// overwritten, and writing it mid-init raced the scan-mode setup and left the
/// speaker invisible. A couple of seconds is comfortably past both.
static void service_bluetooth_identity() {
  if (!bt_started || bt_identity_applied) return;
  if (millis() - bt_started_at < 2500) return;
  bt_identity_applied = true;

  // ESP32-A2DP never sets a class of device, so the sink inherits Bluedroid's
  // default and phones list it as a nondescript "other" device: a generic icon,
  // and on some Android builds no offer to connect it for media at all. Say
  // what this is -- an audio/video loudspeaker that renders audio.
  esp_bt_cod_t cod = {};
  cod.major = ESP_BT_COD_MAJOR_DEV_AV;
  cod.minor = BT_COD_MINOR_LOUDSPEAKER;
  cod.service = ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO;
  const esp_err_t err = esp_bt_gap_set_cod(cod, ESP_BT_SET_COD_ALL);
  LOGF("[bt] class of device: %s\n", esp_err_to_name(err));

  // And belt-and-braces: say out loud that we want to be findable. Nothing
  // above should have left us hidden, but "the speaker is invisible" is an
  // expensive failure to debug from the other end of a phone.
  if (!a2dp_sink.is_connected()) {
    a2dp_sink.set_discoverability(product_pairing_allowed() ? ESP_BT_GENERAL_DISCOVERABLE : ESP_BT_NON_DISCOVERABLE);
    LOGLN("[bt] discoverable");
  }
}

/// Brings the A2DP sink up, in the one mode that has Bluetooth in it.
///
/// In every other mode the sink is never started at all -- not started and
/// quiet, but never initialised, so the antenna and the controller's heap stay
/// entirely with Wi-Fi. See the note in management.h.
static void service_bluetooth_start() {
  if (bt_started) return;
  if (!radio_mode_has_a2dp(management_radio_mode())) return;

  const uint32_t heap_before = ESP.getFreeHeap();
  a2dp_sink.set_volume(product_start_volume());
  a2dp_sink.start(DEVICE_NAME);
  bt_started = true;
  bt_started_at = millis();
  management_set_bt_active(true);
  ps_set_bt_active(true);
  // The heap either side of the bring-up, because this is the number that
  // decides whether the OTA TLS handshake later has room. Cheap to print once,
  // tedious to guess at.
  LOGF("Discoverable as \"%s\" - pair from your phone. (heap %u -> %u)\n",
                DEVICE_NAME, (unsigned)heap_before,
                (unsigned)ESP.getFreeHeap());
  // Chime once the radio is up: the speaker is ready to be paired.
  pending_melody = MELODY_ID_NOTIFY;
}

/*
 * Brings up the DFPlayer, and then leaves it alone.
 *
 * Started from loop() rather than setup() for two reasons. The module takes
 * about 1.5 s to come back from the reset the driver opens with, and another
 * second to mount a card, and there is nothing to be gained by making the
 * network wait behind that. And starting it after the console exists means the
 * one failure that actually happens -- TX and RX swapped, which looks exactly
 * like a dead module -- is reported somewhere you can read it.
 *
 * There is no equivalent of service_bluetooth_start()'s "wait for the access
 * point to be done with the antenna" here: the DFPlayer is a serial peripheral
 * and does not touch the radio, so it comes up immediately whatever Wi-Fi is
 * doing.
 *
 * Autoplay is deliberately not "send play at boot". The module reports the card
 * a moment after it has mounted it, and a play command sent before that is
 * answered with "file not found" -- so the request is held until there is a
 * library with files in it to play from, and dropped if that never happens.
 */
static void service_dfplayer() {
  if (!radio_mode_has_dfplayer(management_radio_mode())) return;

  if (!df_started) {
    df_started = true;  // set first: one attempt, success or not

    uint8_t source = 0, volume = 0, eq = 0, loop = 0, loop_folder = 1;
    bool autoplay = false;
    management_df_defaults(&source, &volume, &eq, &loop, &loop_folder, &autoplay);

    if (!df_player_begin((DfSource)source, volume, eq, (DfLoop)loop)) {
      LOGLN("[df] driver did not start; DFPlayer mode has no audio "
                     "source this boot. The dashboard still works -- switch to "
                     "another mode from there.");
      return;
    }
    if (loop == DF_LOOP_FOLDER) df_player_set_loop(DF_LOOP_FOLDER, loop_folder);
    df_autoplay_pending = autoplay;
    // Same chime the other modes play once their source is up.
    pending_melody = MELODY_ID_NOTIFY;
    return;
  }

  if (!df_autoplay_pending) return;

  static uint32_t give_up_at;
  if (give_up_at == 0) give_up_at = millis() + 15000;

  DfStatus d;
  // A stale copy looks like "no module, no files", which the deadline below
  // would then report as the reason autoplay gave up. Wait for a real one; the
  // deadline has fifteen seconds of passes to work with.
  if (!df_player_snapshot(&d)) return;
  if (d.online && d.totalTracks > 0) {
    df_autoplay_pending = false;
    df_player_play_track(1);
    LOGF("[df] autoplay: starting track 1 of %u on the %s\n",
                  (unsigned)d.totalTracks, df_source_name(d.source));
  } else if ((int32_t)(millis() - give_up_at) >= 0) {
    df_autoplay_pending = false;
    LOGF("[df] autoplay gave up: %s\n",
                  !d.online ? "the module never answered"
                  : d.pcLink ? "the card is mounted on a computer"
                             : "no files were found on the selected source");
  }
}

/// Acts on a mode switch the BOOT button asked for. management_switch_mode()
/// persists the choice and restarts, so this never returns when it fires.
static void service_mode_switch() {
  if (!ui_take_mode_switch_request()) return;
  management_switch_mode(management_next_mode());
}

/*
 * Why the chip started.
 *
 * When a mode misbehaves this is the first question and it used to have no
 * answer in the log: a panic, a watchdog and a failing power supply all look
 * identical from the outside -- the speaker just comes back. They need
 * completely different fixes, so the reason goes at the top of every boot.
 *
 * BROWNOUT in particular is not a firmware bug at all. Bringing up Wi-Fi and
 * Bluetooth together roughly doubles the peak current, and a thin USB cable or
 * a marginal supply that carried one radio will not carry two.
 */
/*
 * One line of heap accounting per bring-up stage.
 *
 * Every stage spends from the same pot, and when something later does not fit
 * the question is always "spent on what" -- which a single figure at the end
 * cannot answer. Both numbers matter: a heap that is 40 KB free in 4 KB pieces
 * will refuse an 8 KB allocation while looking perfectly healthy.
 */
/*
 * How close loop() has come to running out of stack, reported before it does.
 *
 * The stack canary is a watchpoint on the last words of the task's stack, and
 * when it fires the board is already dead -- an "Unhandled debug exception"
 * with a corrupted backtrace, which points at whatever happened to be deepest
 * rather than at whatever was using the stack. That is a bad way to find out,
 * and this firmware found out that way once.
 *
 * uxTaskGetStackHighWaterMark() is the same information an hour earlier and
 * costs a subtraction. Warned once per threshold crossing, not once per pass,
 * so a genuinely tight build says so and a healthy one is silent.
 */
static void check_loop_stack() {
  static uint32_t next;
  static uint16_t warnedAt = 0xFFFF;
  const uint32_t now = millis();
  if ((int32_t)(now - next) < 0) return;
  next = now + 5000;

  const UBaseType_t words = uxTaskGetStackHighWaterMark(nullptr);
  const uint16_t bytes = (uint16_t)(words * sizeof(StackType_t));
  // 1 kB is the point at which one more nested call is a real risk. Above it
  // there is nothing useful to say.
  if (bytes >= 1024) {
    warnedAt = 0xFFFF;
    return;
  }
  if (bytes >= warnedAt) return;
  warnedAt = bytes;
  LOGF("[loop] stack is down to %u bytes free at its worst. Something on the "
       "loop task is deep; `diag` lists the tasks. Raising "
       "SET_LOOP_TASK_STACK_SIZE in main.cpp buys room, but finding what is "
       "deep is the better answer.\n", (unsigned)bytes);
}

static void heap_mark(const char *stage) {
  LOGF("[heap] %-18s %6u free, %6u largest\n", stage,
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
}

static const char *reset_reason_text(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_EXT: return "external reset";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "PANIC - crash, see the backtrace above";
    case ESP_RST_INT_WDT: return "interrupt watchdog - something blocked in an ISR";
    case ESP_RST_TASK_WDT: return "task watchdog - a task stopped feeding it";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "BROWNOUT - the supply sagged, not a firmware fault";
    case ESP_RST_DEEPSLEEP: return "wake from deep sleep";
    default: return "unknown";
  }
}

void setup() {
  /*
   * The UART is opened only if something is going to use it. A release build
   * with the log and the console compiled out has nothing to say and nothing to
   * listen for, and an unopened port is one driver, two ring buffers and two
   * pins that stay available for something else.
   */
#if SERIAL_PORT_USED
  Serial.begin(115200);
  delay(200);
#endif
  LOGF("\n=== %s v%s ===\n", APP_NAME, FW_VERSION);
  LOGF("[boot] reset reason: %s | heap %u free, %u largest block\n",
                reset_reason_text(esp_reset_reason()),
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  /*
   * The board, before anything allocates.
   *
   * Two reasons for it being the first thing after the log opens. The internal
   * heap baseline it records is only meaningful while nothing has taken its
   * share yet -- every later measurement in `diag` is read against it. And
   * every allocation decision from here on asks it what this board can do:
   * whether there is external RAM, whether the flash is the size the build was
   * told, and therefore which features are offered at all. A capability
   * answered after the buffer was allocated would be answering the wrong
   * question.
   */
  board_caps_begin();

  status_led_begin(PIN_STATUS_LED, STATUS_LED_ACTIVE_HIGH);

  /*
   * How much AudioTools says for itself.
   *
   * Warning by default, and the reason is in the platformio.ini note about
   * CORE_DEBUG_LEVEL: this library logs from inside the decode path, and
   * pushing that much text out of a 115200 baud UART stalls the I2S writer long
   * enough to underrun.
   *
   * Info and Debug exist for one job -- finding out where an HTTP stream setup
   * dies inside the library, which its own log narrates step by step and ours
   * cannot see from outside. Debug additionally names every header line as it
   * is added, which is what identifies a bad entry in the request header.
   *
   * Build with -DAUDIOTOOLS_LOG=1 or =2, reproduce, and take it out again.
   * See the note in app_config.h.
   */
#if AUDIOTOOLS_LOG >= 2
  AudioLogger::instance().begin(Serial, AudioLogger::Debug);
#elif AUDIOTOOLS_LOG == 1
  AudioLogger::instance().begin(Serial, AudioLogger::Info);
#else
  AudioLogger::instance().begin(Serial, AudioLogger::Warning);
#endif

  // The shared state and the analyser have to exist before anything can write
  // to them, which for the analyser means before the first audio packet.
  DEVICE_NAME = management_device_name(DEVICE_NAME);
  ps_init(DEVICE_NAME);
  audio_probe_init();

  // The ring is claimed here so it goes dark immediately, rather than sitting
  // on whatever the pixels powered up holding for the two seconds the radio
  // takes. Its task starts later, once the stored settings have been applied.
  const bool have_leds = leds_begin();
  heap_mark("leds");

  // Display first: it brings up I2C, which the DS3231 path in soft_clock also
  // uses, and it puts a splash on the panel during the seconds the radio takes.
  const bool have_display = ui_begin();
  // ui_begin() only claims the button when it found a panel; without one the
  // headless reset poll still needs the pull-up.
  if (!have_display && PIN_UI_BUTTON >= 0) pinMode(PIN_UI_BUTTON, INPUT_PULLUP);
  heap_mark("display");

  // Before a2dp_sink.start(), because the optional NTP sync needs the radio to
  // itself -- Wi-Fi and Bluetooth Classic share one antenna, and overlapping
  // them is how you get dropouts.
  soft_clock_begin();
  heap_mark("clock");

  /*
   * I2S before either radio, and this ordering is load-bearing.
   *
   * The DMA descriptors and their buffers have to come out of internal
   * DMA-capable RAM, which is the one pool here that nothing can be traded for.
   * Started after the radio there can be eleven kilobytes left and a largest
   * block of ten, and i2s_alloc_dma_desc() simply fails -- silently as far as
   * the speaker is concerned, because every write after that goes to a channel
   * that never opened. Started here it is asking for three kilobytes out of a
   * hundred and forty, which cannot fail. The radio then fits around it rather
   * than the other way about.
   *
   * Nothing between here and management_begin() touched I2S, so this is a move,
   * not a duplication.
   */
  auto cfg = make_i2s_config();
  LOGF("[i2s] %u x %u B of DMA (~%u ms at %u Hz)\n",
       (unsigned)cfg.buffer_count, (unsigned)cfg.buffer_size,
       (unsigned)((6u * cfg.buffer_count * cfg.buffer_size) /
                  (SAMPLE_RATE / 1000u * 4u)),
       (unsigned)SAMPLE_RATE);
  const bool audioReady = i2s.begin(cfg);
  if (!audioReady) {
    LOGLN("[i2s] the output channel would not open; there will be no "
                   "sound. This is almost always a DMA allocation that failed.");
  }
  heap_mark("i2s");

  // Wi-Fi is brought up before Bluetooth starts so the shared radio is never
  // reconfigured in the middle of an A2DP stream. Connection is asynchronous;
  // an unreachable network falls back to the setup AP after 15 seconds.
  management_begin(a2dp_sink);
  // The network corruption monitor walks all heaps on core 0 every 200 ms.
  // Bluetooth needs that core and internal RAM for its controller tasks.
  if (radio_mode_has_wifi(management_radio_mode())) heap_guard_begin();
  product_begin();
  // The number that decides whether the rest of this boot can succeed: what is
  // left once Wi-Fi has taken its share. In Bluetooth mode the sink has not
  // taken its share yet.
  LOGF("[boot] after network start: heap %u free, %u largest block\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  // Must be installed before set_volume() below, which is what first enables it.
  a2dp_sink.set_volume_control(&volume_control);

  a2dp_sink.set_on_connection_state_changed(on_connection_state_changed);
  a2dp_sink.set_on_audio_state_changed(on_audio_state_changed);
  a2dp_sink.set_avrc_metadata_callback(on_avrc_metadata);
  a2dp_sink.set_avrc_connection_state_callback(on_avrc_connection_state);
  a2dp_sink.set_avrc_rn_playstatus_callback(on_avrc_playstatus);
  a2dp_sink.set_avrc_rn_track_change_callback(on_avrc_track_change);
  a2dp_sink.set_peer_name_callback(on_peer_name);
  a2dp_sink.set_sample_rate_callback(on_sample_rate);

  // Position notifications every second rather than the library's default ten,
  // so the progress bar has something recent to interpolate from. One AVRCP
  // message per second is nothing next to the audio stream.
  a2dp_sink.set_avrc_rn_play_pos_callback(on_avrc_play_pos, 1);

  // The library's default metadata mask leaves out PLAYING_TIME, which is the
  // track length -- without it there is no denominator for the progress bar.
  a2dp_sink.set_avrc_metadata_attribute_mask(
      ESP_AVRC_MD_ATTR_TITLE | ESP_AVRC_MD_ATTR_ARTIST |
      ESP_AVRC_MD_ATTR_ALBUM | ESP_AVRC_MD_ATTR_TRACK_NUM |
      ESP_AVRC_MD_ATTR_NUM_TRACKS | ESP_AVRC_MD_ATTR_GENRE |
      ESP_AVRC_MD_ATTR_PLAYING_TIME);

  // Reconnect to the last phone automatically after a reboot / walk-out-of-range.
  a2dp_sink.set_auto_reconnect(true);

  // Keep the I2S channel open when the stream suspends. By default the library
  // calls end() on the output at every pause, which would leave the melodies
  // writing into a closed channel (I2SStream::write returns 0 when inactive) --
  // and stopping/restarting the channel pops through the DAC anyway.
  a2dp_sink.set_output_active_by_state(false);

  // Bluetooth is started from loop() rather than here. While the setup access
  // point is open, management asks for the radio to itself -- see the note in
  // management.h. On a speaker that already has Wi-Fi, or with the setup window
  // switched off, this fires immediately and nothing is delayed.
  service_bluetooth_start();

  /*
   * Alarms and announcements also work offline: the clock is local and the
   * clips are in flash. Battery warnings remain available in Bluetooth mode.
   * The dashboard history ring is allocated only in network modes.
   */
  // History is consumed by the dashboard, which does not exist offline.
  if (radio_mode_has_wifi(management_radio_mode())) telemetry_begin();
  alarm_set_hooks(alarm_set_volume, alarm_chime, alarm_stop_audio);
  alarm_begin();
  audio_eq_set_sample_rate(SAMPLE_RATE);
  voice_set_sample_rate(SAMPLE_RATE);

  /*
   * Internet radio, in the two modes that have Wi-Fi.
   *
   * After management_begin(), because it needs to know whether this mode raised
   * a network at all, and it hands over the I2S stream that was opened above --
   * in Wi-Fi mode nothing else is writing to it, which is exactly why there is
   * room for a radio there.
   */
  /*
   * The capability check as well as the mode check, and the second one is not
   * redundant.
   *
   * On a WROOM build net_radio_begin() is an inline stub and this costs nothing.
   * The case that matters is a WROVER whose external RAM did not initialise:
   * the code IS in the image, the mode does have Wi-Fi, and starting the radio
   * would create its task and reach for a stream buffer that cannot be had.
   * board_can() has already answered no and the dashboard is already saying so
   * -- starting it anyway would make the dashboard a liar and the failure a
   * null pointer somewhere in a decoder.
   */
  if (radio_mode_has_wifi(management_radio_mode())) {
    if (board_can(BOARD_CAP_NET_RADIO)) {
      net_radio_begin(&i2s);
    } else if (CAP_NET_RADIO) {
      // Compiled in but unavailable on this board, which is worth one line:
      // "no radio page" on a build that has one is otherwise a mystery.
      LOGF("[radio] not started: %s\n", board_why_not(BOARD_CAP_NET_RADIO));
    }

    /*
     * The UPnP/DLNA renderer, in both profiles that have a network.
     *
     * Not only the Wi-Fi-only one. A speaker in Wi-Fi + DFPlayer mode is on
     * the network and has the decoder, so there is no reason a controller
     * should not be able to push a track at it -- and whichever source was
     * playing stops when the other starts, which is enforced in
     * startPlayback() in dlna.cpp rather than assumed here.
     *
     * dlna_begin() returns false quietly when the owner has not enabled it,
     * which is the default and the right one: UPnP has no authentication.
     * dlna_loop() brings it up later once the station has an address, so
     * nothing in setup() has to wait for the network.
     */
    dlna_begin();
  }

  // The mode decides which audio path exists at all, and the screens say
  // different things for each -- there is no "pair your phone" on a speaker
  // that receives over the network. Fixed here and never changed again;
  // switching modes reboots.
  ps_set_source(radio_mode_has_a2dp(management_radio_mode())     ? PS_SRC_BLUETOOTH
                : radio_mode_has_dfplayer(management_radio_mode()) ? PS_SRC_DFPLAYER
                : net_radio_running()                             ? PS_SRC_RADIO
                                                                  : PS_SRC_NONE);
  // The DFPlayer needs nothing from the network, so it starts here.
  service_dfplayer();

  /*
   * The self-test line: what this boot actually found.
   *
   * Every optional part of this speaker is absent-tolerant by design -- no
   * panel, no RTC, no ring, no module, no cell, and the firmware carries on
   * without mentioning it again. That is the right behaviour and it has one
   * cost: a peripheral that is fitted but not working is indistinguishable from
   * one that was never fitted, and the only difference between them is a line
   * of log at boot that nobody wrote. This is that line, and it is also what
   * `diag` prints in more detail later.
   */
  LOGF("[boot] self-test: oled %s | rtc %s | ring %s | dfplayer %s | "
                "battery %s\n",
                ui_present() ? "yes" : "no", soft_clock_rtc_state_name(),
                have_leds ? "yes" : "no",
                !radio_mode_has_dfplayer(management_radio_mode()) ? "n/a in this mode"
                : df_player_running()                            ? "starting"
                                                                 : "not started",
                battery_present() ? "reading" : "no cell / gauge off");

  /*
   * Say hello, but only when there was a goodbye.
   *
   * On an ordinary boot the splash ui_begin() already drew is the greeting and
   * a second one would just delay the first useful screen. Waking from standby
   * is the case that needs acknowledging: the panel went dark deliberately, and
   * coming back to a carousel mid-rotation gives no sign that the button press
   * was what did it. The overlay is raised before ui_start() so it is the first
   * thing the task draws.
   */
  if (power_woke_from_sleep()) {
    LOGLN("[boot] woke from standby");
    ui_show_system_status(UI_STATUS_WELCOME, "Good morning", DEVICE_NAME, -1,
                          2600);
  }

  // Radio is up: hand the panel over to the UI task, which from here on owns it.
  if (have_display) ui_start();
  // management_begin() has loaded and applied the stored lighting by now, so
  // the first frame this task draws is already the one the owner chose.
  if (have_leds) leds_start();

  LOGLN("Type 'help' for the serial commands (clock, screens, radio).");
  // Confirm trial firmware offline too; this starts no network/update service.
  ota_health_begin(audioReady);
}

// Keep this scratch space out of loop()'s frame: HTTP/TLS handlers need that
// stack while they run, but they never run concurrently with this helper.
static void __attribute__((noinline)) service_soundscape() {
  if (dac_busy() || voice_busy()) return;
  int16_t soundscape[256 * 2];
  size_t count = product_noise_render(soundscape, 256);
  if (count) {
    product_dsp(soundscape, count);
    audio_probe_feed((const Frame *)soundscape, count);
    i2s.write((const uint8_t *)soundscape, count * 4);
  }
}

void loop() {
  heap_guard_loop_tick();
  // A2DP, I2S and the display all run in their own FreeRTOS tasks. What is left
  // here is the status LED, the melodies a callback queued, the serial log and
  // the console.
  service_factory_reset();
  service_mode_switch();
  service_bluetooth_start();
  service_bluetooth_identity();
  service_dfplayer();
  service_melody();
  // After the melodies: a connect chime and an announcement queued by the same
  // event should be heard in that order, which is the order they happened in.
  service_voice();
  service_alarm_chime();
  // Before update_status_led(): the LED asks whether the cell is critical, and a
  // sample taken after that decision is one frame stale in the one indicator
  // that is meant to be urgent.
  battery_loop();
  // Straight after the gauge and before the indicator: the policy reads the
  // sample battery_loop() just took, and muting the LED is one of the things it
  // may decide to do.
  power_tick();
  update_status_led();
  log_state_changes();
  soft_clock_tick();
  management_loop();
  if (radio_mode_has_dfplayer(management_radio_mode())) df_player_loop();
  if (radio_mode_has_wifi(management_radio_mode())) {
    net_radio_loop();
    dlna_loop();
    telemetry_loop();
  }
  // After the sources have published their state, so an alarm that starts one
  // sees it running on the same pass rather than the next.
  alarm_loop();
  product_loop();
  if (product_take_focus_cue() && !dac_busy()) { melodyVolume = product_start_volume(); pending_melody = MELODY_ID_NOTIFY; }
  service_soundscape();
  if (bt_started) {
    static int pairingState = -1;
    const int next = product_pairing_allowed() ? 1 : 0;
    if (next != pairingState) {
      a2dp_sink.set_discoverability(next ? ESP_BT_GENERAL_DISCOVERABLE : ESP_BT_NON_DISCOVERABLE);
      pairingState = next;
    }
  }
  ota_health_tick();
  check_loop_stack();

  poll_console();
  delay(product_noise_active() ? 1 : 10);
}
