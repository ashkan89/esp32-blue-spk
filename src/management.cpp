#include "product.h"
#include "time_shift.h"
#include "ota_guard.h"
#include "update_body.h"
#include <atomic>
#include <new>
#include "app_config.h"
#include "board_caps.h"
#include "management.h"

#include "heap_guard.h"

#if MANAGEMENT_ENABLED

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <Preferences.h>
#include <Update.h>
#include <ESPmDNS.h>
#include <WebServer.h>
#include <detail/RequestHandler.h>
#include <WiFi.h>
#include <esp_bt.h>
#include <esp_gap_bt_api.h>
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_random.h>
#include <mbedtls/base64.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/ssl.h>
#include <nvs_flash.h>
#include <esp_system.h>
#include <esp_wifi.h>

#include "BluetoothA2DPSink.h"
#include "alarm_clock.h"
#include "audio_eq.h"
#include "audio_probe.h"
#include "battery.h"
#include "df_player.h"
#include "dlna.h"
#include "home_assistant.h"
#include "leds.h"
#include "net_radio.h"
#include "telemetry.h"
#include "voice.h"
#include "player_state.h"
#include "power.h"
#include "soft_clock.h"
#include "status_led.h"
#include "ui.h"
#include "web_assets_gzip.h"

namespace {

struct Settings {
  String ssid;
  String wifiPassword;
  String hostname;
  String apPassword;
  String adminPassword;
  String deviceName;
  String githubRepo;
  String githubAsset;
  String githubToken;
  bool apAlways;

  /*
   * The UPnP/DLNA renderer, off unless the owner turned it on.
   *
   * Off is the default and it is a security decision rather than a
   * conservative one: UPnP has no authentication, so anything on the LAN
   * that can reach the renderer's port can make this speaker play a URL.
   * Every renderer on the market is like that; the difference here is that
   * it is not running until somebody who got past the dashboard's password
   * says so. See the note at the top of src/dlna.h.
   */
  bool dlnaEnabled;

  // DFPlayer boot defaults. The module forgets everything at power-off, so the
  // firmware has to hand it a source, a volume and an EQ every time; these are
  // the values the dashboard's "Save as startup defaults" button stores.
  uint8_t dfSource;
  uint8_t dfVolume;  // module scale, 0..DF_VOLUME_MAX
  uint8_t dfEq;
  uint8_t dfLoop;
  uint8_t dfLoopFolder;
  bool dfAutoplay;   // start playing as soon as the card is found

  // The battery pack. These describe hardware, not preference: the divider and
  // the trim are what turn an ADC reading into a voltage, and getting them from
  // NVS rather than from a build flag is what lets one firmware serve a 1S and
  // a 2S build.
  bool batteryEnabled;
  float batteryDivider;
  float batteryCalibration;
  float batteryFull;
  float batteryEmpty;
  uint8_t batteryCells;
  uint8_t batteryLow;
  uint8_t batteryCritical;

  // Saved panel contrast and blanking. See ui.h for what the
  // two timed modes each count as a reason to stay on.
  uint8_t oledBrightnessLevel;
  uint8_t oledBlankMode;
  uint16_t oledBlankAfterS;

  // Power saving: a PowerMode, and the battery percentage AUTO engages at or
  // below. See power.h for what saving actually switches off.
  uint8_t powerMode;
  uint8_t powerThreshold;

  // Standby: a SleepMode, and how long the speaker has to be doing nothing.
  uint8_t sleepMode;
  uint16_t sleepAfterS;

  // The on-board indicator: a StatusLedMode, and how long after an event a
  // timed indicator stays lit. Power saving overrides both; see status_led.h.
  uint8_t statusLedMode;
  uint16_t statusLedAfterS;

  LedConfig leds;

  // The five-band tone stack and its preset. Lives here rather than in
  // audio_eq.cpp because NVS in this firmware has one owner, and because the
  // settings backup has to be able to carry it.
  EqConfig eq;

  // Spoken announcements: the master switch, the level and which categories may
  // interrupt. See voice.h for why the categories are separate.
  VoiceConfig voice;

  /*
   * Which announcement to play for which phone.
   *
   * Stored as text -- "aabbccddeeff:dev_phone,001122334455:bt_connected" -- and
   * not as a packed struct, deliberately. The clip is named rather than indexed
   * because clip *indices* move whenever somebody edits the phrase file and
   * regenerates voice_clips.h, and a mapping that silently starts announcing
   * "battery critically low" when a phone connects is worse than one that
   * quietly stops working. Names survive; positions do not.
   */
  String voiceDevices;

  HaConfig ha;
};

struct UpdateState {
  char phase[16];
  char message[128];
  char tag[40];
  char releaseName[80];
  char assetName[96];
  char releaseUrl[192];
  uint32_t done;
  uint32_t total;
  bool available;
  bool busy;
};

Preferences prefs;
Settings settings;
WebServer server(80);
BluetoothA2DPSink *sink;
String stableDeviceName;
String apName;
bool apRunning;
bool apExpired;
uint32_t apOpenedAt;
bool announcedIp;
uint32_t wifiStartedAt;
bool rebootPending;
uint32_t updatePhaseAt;  // when updateState.phase last changed
// When the station last came up, and whether the boot-time update check has
// already run. See serviceStartupUpdateCheck().
uint32_t stationUpAt;
bool startupCheckDone;
bool startupCheckHadClock;
// Deliberate station retries while the setup AP is up. See startAccessPoint()
// for why the core's own auto-reconnect cannot be left switched on.
uint32_t staRetryAt;
uint32_t staRetryStartedAt;
constexpr uint32_t STA_RETRY_PERIOD_MS = 120000;
constexpr uint32_t STA_RETRY_WINDOW_MS = 15000;
// How long the saved network gets before the recovery access point is raised.
// A cold boot brings up Wi-Fi, Bluetooth and DHCP at once; 15 s was short
// enough that a merely slow router looked like a dead one, and raising the AP
// parks the station and quiets Bluetooth, so a wrong call here is expensive.
constexpr uint32_t FIRST_CONNECT_GRACE_MS = 30000;
constexpr uint16_t AP_BEACON_INTERVAL_MS = 300;

bool btActive;
uint8_t apClients;
// Which radio owns the antenna this boot. Persisted, so a power cut brings the
// speaker back doing whatever it was doing.
RadioMode radioMode = RADIO_MODE_MANAGEMENT;

/*
 * The boot sentinel.
 *
 * A mode that crashes during start-up takes the dashboard and the serial
 * console down with it, and the BOOT button needs the UI task to be running to
 * offer anything -- so a speaker that reboot-loops in one mode has no way back
 * to a mode that works. That is not an acceptable failure for a setting the
 * user can change from a web page.
 *
 * So each boot into a mode other than Wi-Fi writes a strike to NVS before it
 * tries anything, and clears it once the speaker has been up long enough to
 * call it stable. Two boots that never reach that point and the next one falls
 * back to Wi-Fi mode for DFPlayer. Bluetooth stays offline after failures;
 * enabling Wi-Fi requires an explicit mode change. The count survives a reset:
 * that is the whole
 * point of keeping it in flash rather than in RAM.
 */
constexpr uint8_t BOOT_STRIKES_MAX = 2;
constexpr uint32_t BOOT_STABLE_MS = 20000;
uint8_t bootStrikes;
bool bootStrikePending;
uint8_t mutedFrom = 80;
bool browserUploadAccepted;
bool browserUploadOk;
size_t browserUploadTotal;
char browserUploadError[96];
portMUX_TYPE updateMux = portMUX_INITIALIZER_UNLOCKED;
UpdateState updateState = {"idle", "Ready", "", "", "", "", 0, 0, false, false};

/*
 * Trust anchors for the updater.
 *
 * This used to pin a single root, DigiCert Global Root G2. GitHub has since
 * moved: api.github.com now chains to Sectigo Public Server Authentication
 * Root E46, and release assets are served from a host with a Let's Encrypt
 * chain. Neither validates against a DigiCert root, so every request failed the
 * TLS handshake and HTTPClient reported it as HTTP -1 (connection refused) --
 * a number that tells you nothing about what actually went wrong.
 *
 * Pinning one root was the mistake, not the choice of root. The IDF ships the
 * Mozilla root store as a compact bundle linked into libmbedtls; using it costs
 * about 68 KB of flash, which this 16 MB board has in abundance, and survives
 * the next CA change without a firmware update. Verification stays on: this
 * connection writes executable code to flash.
 */
extern const uint8_t rootCaBundleStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t rootCaBundleEnd[] asm("_binary_x509_crt_bundle_end");

void trustPublicRoots(NetworkClientSecure &tls) {
  tls.setCACertBundle(rootCaBundleStart,
                      (size_t)(rootCaBundleEnd - rootCaBundleStart));
}

// HTTPClient reports transport failures as small negative numbers that mean
// nothing on a dashboard. Turn them back into words.
String httpErrorText(int code) {
  if (code > 0) return String("HTTP ") + code;
  return HTTPClient::errorToString(code) + " (" + code + ")";
}

void startResponder();  // defined with the other web plumbing, below

String cleanHostname(String value) {
  value.trim();
  value.toLowerCase();
  String out;
  for (size_t i = 0; i < value.length() && out.length() < 31; ++i) {
    const char c = value[i];
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        (c == '-' && out.length() && out[out.length() - 1] != '-')) out += c;
  }
  while (out.endsWith("-")) out.remove(out.length() - 1);
  return out.length() ? out : APP_NAME;
}

String cleanDeviceName(String value, const char *fallback) {
  value.trim();
  if (!value.length()) value = fallback;
  if (value.length() > 31) value.remove(31);
  return value;
}

String defaultApName() {
  const uint32_t id = (uint32_t)(ESP.getEfuseMac() & 0xFFFFFF);
  char buf[32];
  snprintf(buf, sizeof(buf), "esp32-blue-spk-%06lX", (unsigned long)id);
  return String(buf);
}

// Deferred flash write for the lighting: set when something changes, cleared
// by saveLedSettings() once the dashboard has stopped sending.
bool ledsDirty;
uint32_t ledsDirtyAt;
constexpr uint32_t LEDS_PERSIST_QUIET_MS = 1200;
void saveLedSettings();
bool audioDirty;
uint32_t audioDirtyAt;
constexpr uint32_t AUDIO_PERSIST_QUIET_MS = 1200;

/*
 * Reads a struct back out of NVS, or leaves the caller's defaults in place.
 *
 * Every one of these blobs is a versionless C struct, which is fine as long as
 * a blob written by a different firmware version can never be adopted at the
 * wrong size -- a shorter one would leave the tail uninitialised and a longer
 * one would overrun. Comparing the length is the whole check, and it is enough:
 * a struct that changed shape changed size in every case that has come up, and
 * the fallback is the factory default rather than a crash.
 */
template <typename T>
void loadBlob(const char *key, T *out) {
  if (prefs.getBytesLength(key) == sizeof(T)) prefs.getBytes(key, out, sizeof(T));
}

void loadSettings(const char *fallbackName) {
  prefs.begin("speaker-web", false);
  settings.ssid = prefs.getString("ssid", "");
  settings.wifiPassword = prefs.getString("wifiPass", "");
  settings.hostname = cleanHostname(prefs.getString("hostname", APP_NAME));
  if (settings.hostname == "esp32-speaker") settings.hostname = APP_NAME;
  settings.apPassword = prefs.getString("apPass", "speaker-setup");
  if (settings.apPassword.length() < 8) settings.apPassword = "speaker-setup";
  settings.adminPassword = prefs.getString("adminPass", "admin");
  if (!settings.adminPassword.length()) settings.adminPassword = "admin";
  if (settings.apPassword == "speaker-setup" || settings.adminPassword == "admin") {
    char provisioned[17];
    snprintf(provisioned, sizeof(provisioned), "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    if (settings.apPassword == "speaker-setup") { settings.apPassword = provisioned; prefs.putString("apPass", settings.apPassword); }
    if (settings.adminPassword == "admin") { settings.adminPassword = provisioned; prefs.putString("adminPass", settings.adminPassword); }
    // A factory/headless unit prints its label once, even in a quiet build.
    Serial.begin(115200);
    Serial.printf("PROVISION %012llX %s\n", ESP.getEfuseMac(), provisioned);
    Serial.flush();
#if !SERIAL_PORT_USED
    Serial.end();
#endif
  }
  settings.deviceName = cleanDeviceName(prefs.getString("deviceName", fallbackName), fallbackName);
  if (settings.deviceName == "ESP32 Speaker") settings.deviceName = APP_NAME;
  settings.githubRepo = prefs.getString("ghRepo", DEFAULT_GITHUB_REPO);
  settings.githubAsset = prefs.getString("ghAsset", DEFAULT_GITHUB_ASSET);
  if (settings.githubAsset == "*.bin") settings.githubAsset = DEFAULT_GITHUB_ASSET;
  settings.githubToken = prefs.getString("ghToken", "");
  settings.apAlways = prefs.getBool("apAlways", false);
  settings.dlnaEnabled = prefs.getBool("dlnaOn", false);

  settings.dfSource = prefs.getUChar("dfSrc", (uint8_t)DF_SRC_SD);
  settings.dfVolume = prefs.getUChar("dfVol", DF_VOLUME_DEFAULT);
  settings.dfEq = prefs.getUChar("dfEq", 0);
  settings.dfLoop = prefs.getUChar("dfLoop", (uint8_t)DF_LOOP_OFF);
  settings.dfLoopFolder = prefs.getUChar("dfLoopF", 1);
  settings.dfAutoplay = prefs.getBool("dfAuto", false);
  if (settings.dfVolume > DF_VOLUME_MAX) settings.dfVolume = DF_VOLUME_MAX;
  if (settings.dfEq > 5) settings.dfEq = 0;
  if (settings.dfLoop > (uint8_t)DF_LOOP_RANDOM) settings.dfLoop = DF_LOOP_OFF;

  // Off until asked for: see the note on PIN_BATTERY_SENSE in hw_config.h. The
  // pin is ready, the settings card is there, and one switch starts it.
  settings.batteryEnabled = prefs.getBool("batOn", false);
  settings.batteryDivider = prefs.getFloat("batDiv", BATTERY_DIVIDER_DEFAULT);
  settings.batteryCalibration = prefs.getFloat("batCal", BATTERY_CALIBRATION_DEFAULT);
  settings.batteryCells = prefs.getUChar("batCells", 1);
  settings.batteryFull = prefs.getFloat("batFull", BATTERY_FULL_V_DEFAULT);
  settings.batteryEmpty = prefs.getFloat("batEmpty", BATTERY_EMPTY_V_DEFAULT);
  settings.batteryLow = prefs.getUChar("batLow", BATTERY_LOW_PCT_DEFAULT);
  settings.batteryCritical = prefs.getUChar("batCrit", BATTERY_CRITICAL_PCT_DEFAULT);

  settings.oledBrightnessLevel = min(prefs.getUChar("uiLevel", 1), (uint8_t)2);
  settings.oledBlankMode = prefs.getUChar("uiBlank", UI_BLANK_MODE_DEFAULT);
  settings.oledBlankAfterS = prefs.getUShort("uiBlankS", UI_BLANK_AFTER_S_DEFAULT);
  if (settings.oledBlankMode > (uint8_t)UI_BLANK_ALWAYS) {
    settings.oledBlankMode = (uint8_t)UI_BLANK_NEVER;
  }
  settings.oledBlankAfterS = (uint16_t)constrain(
      (int)settings.oledBlankAfterS, (int)UI_BLANK_AFTER_S_MIN,
      (int)UI_BLANK_AFTER_S_MAX);
  // The panel may not exist yet -- ui_begin() runs later in some modes -- but
  // ui_set_blank() only writes two variables the render task reads, so this is
  // safe here and saves a second place that has to remember to apply it.
  ui_set_blank((UiBlankMode)settings.oledBlankMode, settings.oledBlankAfterS);
  ui_set_brightness_level(settings.oledBrightnessLevel);

  settings.powerMode = prefs.getUChar("pwrMode", (uint8_t)POWER_MODE_OFF);
  settings.powerThreshold = prefs.getUChar("pwrPct", 20);
  if (settings.powerMode > (uint8_t)POWER_MODE_AUTO) {
    settings.powerMode = (uint8_t)POWER_MODE_OFF;
  }
  if (settings.powerThreshold > 100) settings.powerThreshold = 100;
  // AUTO cannot engage yet -- battery_begin() has not run, so the gauge reads
  // nothing and decide() reports itself blind. power_tick() from the loop picks
  // it up as soon as there is a reading, which is the point of the tick.
  power_configure((PowerMode)settings.powerMode, settings.powerThreshold);

  settings.sleepMode = prefs.getUChar("slpMode", (uint8_t)SLEEP_MODE_OFF);
  settings.sleepAfterS = prefs.getUShort("slpS", POWER_SLEEP_AFTER_S_DEFAULT);
  if (settings.sleepMode > (uint8_t)SLEEP_MODE_SAVING) {
    settings.sleepMode = (uint8_t)SLEEP_MODE_OFF;
  }
  settings.sleepAfterS = (uint16_t)constrain(
      (int)settings.sleepAfterS, (int)POWER_SLEEP_AFTER_S_MIN,
      (int)POWER_SLEEP_AFTER_S_MAX);
  power_configure_sleep((SleepMode)settings.sleepMode, settings.sleepAfterS);

  // The indicator. Only two variables the tick reads, so this is safe whether or
  // not status_led_begin() has run yet. On by default: a board with no other
  // indicator should not boot dark because nobody has visited Settings.
  settings.statusLedMode = prefs.getUChar("indMode", (uint8_t)STATUS_LED_MODE_ON);
  settings.statusLedAfterS = prefs.getUShort("indS", STATUS_LED_AFTER_S_DEFAULT);
  if (settings.statusLedMode >= (uint8_t)STATUS_LED_MODE_COUNT) {
    settings.statusLedMode = (uint8_t)STATUS_LED_MODE_ON;
  }
  settings.statusLedAfterS = (uint16_t)constrain(
      (int)settings.statusLedAfterS, (int)STATUS_LED_AFTER_S_MIN,
      (int)STATUS_LED_AFTER_S_MAX);
  status_led_configure((StatusLedMode)settings.statusLedMode,
                       settings.statusLedAfterS);

  /*
   * The ring. Loaded in every radio mode, not just the ones with a dashboard:
   * a Bluetooth-only speaker still has lights on it, and they should come back
   * the colour they were left. leds_configure() only writes a struct, so this
   * is safe before leds_begin() has claimed the pin.
   */
  settings.leds.enabled = prefs.getBool("ledOn", true);
  settings.leds.effect = prefs.getUChar("ledFx", LED_DEFAULT_EFFECT);
  settings.leds.brightness = prefs.getUChar("ledBri", LED_DEFAULT_BRIGHTNESS);
  settings.leds.speed = prefs.getUChar("ledSpd", LED_DEFAULT_SPEED);
  settings.leds.reactivity = prefs.getUChar("ledRct", LED_DEFAULT_REACTIVITY);
  settings.leds.color = prefs.getULong("ledCol", LED_DEFAULT_COLOR);
  settings.leds.color2 = prefs.getULong("ledCol2", LED_DEFAULT_COLOR2);
  settings.leds.idleOff = prefs.getBool("ledIdle", LED_IDLE_OFF_DEFAULT);
  settings.leds.idleAfterS = prefs.getUShort("ledIdleS", LED_IDLE_AFTER_S_DEFAULT);
  if (settings.leds.effect >= LED_FX_COUNT) settings.leds.effect = LED_DEFAULT_EFFECT;
  if (settings.leds.reactivity > 100) settings.leds.reactivity = 100;
  settings.leds.idleAfterS = (uint16_t)constrain(
      (int)settings.leds.idleAfterS, (int)LED_IDLE_AFTER_S_MIN,
      (int)LED_IDLE_AFTER_S_MAX);
  leds_configure(settings.leds);

  /*
   * The tone stack, the announcements and the Home Assistant client.
   *
   * Defaults first, then whatever NVS holds on top -- the ordinary pattern,
   * and the reason loadBlob() leaves the caller's value alone when the key
   * is missing or the wrong size.
   *
   * These three lived in handleLeds() until it was noticed that the sound
   * settings did not survive a reboot, which is exactly what that meant:
   * saveAudioSettings() wrote them faithfully and nothing ever read them
   * back unless somebody happened to POST to /api/leds. Every boot applied
   * a zeroed struct instead, so the equaliser came up flat, the
   * announcements came up at their default level, and the broker settings
   * came up empty.
   *
   * They belong here, in every radio mode and not only the ones with a
   * dashboard: Bluetooth mode has no web page to configure an equaliser
   * from, so a curve dialled in over Wi-Fi has to be picked up at boot or
   * it would only ever apply in the mode it was set in. management_begin()
   * calls applyAudioSettings() straight after this for that reason.
   */
  audio_eq_defaults(&settings.eq);
  loadBlob("eq", &settings.eq);
  voice_defaults(&settings.voice);
  loadBlob("voice", &settings.voice);
  settings.voiceDevices = prefs.getString("voiceDev", "");
  ha_defaults(&settings.ha, settings.hostname.c_str());
  loadBlob("haCfg", &settings.ha);

  stableDeviceName = settings.deviceName;
}

/// Hands the stored pack description to the gauge. Called from
/// management_begin() before the gauge starts, and again on every settings save.
void applyAudioSettings() {
  audio_eq_configure(settings.eq);
  voice_configure(settings.voice);
  ha_configure(settings.ha);
}

void applyBatterySettings() {
  battery_configure(settings.batteryEnabled, settings.batteryDivider,
                    settings.batteryCalibration, settings.batteryFull,
                    settings.batteryEmpty, settings.batteryCells,
                    settings.batteryLow, settings.batteryCritical);
}

void saveSettings() {
  prefs.putString("ssid", settings.ssid);
  prefs.putString("wifiPass", settings.wifiPassword);
  prefs.putString("hostname", settings.hostname);
  prefs.putString("apPass", settings.apPassword);
  prefs.putString("adminPass", settings.adminPassword);
  prefs.putString("deviceName", settings.deviceName);
  prefs.putString("ghRepo", settings.githubRepo);
  prefs.putString("ghAsset", settings.githubAsset);
  prefs.putString("ghToken", settings.githubToken);
  prefs.putBool("apAlways", settings.apAlways);
  prefs.putBool("dlnaOn", settings.dlnaEnabled);

  prefs.putUChar("dfSrc", settings.dfSource);
  prefs.putUChar("dfVol", settings.dfVolume);
  prefs.putUChar("dfEq", settings.dfEq);
  prefs.putUChar("dfLoop", settings.dfLoop);
  prefs.putUChar("dfLoopF", settings.dfLoopFolder);
  prefs.putBool("dfAuto", settings.dfAutoplay);

  prefs.putBool("batOn", settings.batteryEnabled);
  prefs.putFloat("batDiv", settings.batteryDivider);
  prefs.putFloat("batCal", settings.batteryCalibration);
  prefs.putUChar("batCells", settings.batteryCells);
  prefs.putFloat("batFull", settings.batteryFull);
  prefs.putFloat("batEmpty", settings.batteryEmpty);
  prefs.putUChar("batLow", settings.batteryLow);
  prefs.putUChar("batCrit", settings.batteryCritical);

  prefs.putUChar("uiBlank", settings.oledBlankMode);
  prefs.putUShort("uiBlankS", settings.oledBlankAfterS);
  management_store_display_brightness(settings.oledBrightnessLevel);

  prefs.putUChar("pwrMode", settings.powerMode);
  prefs.putUChar("pwrPct", settings.powerThreshold);
  prefs.putUChar("slpMode", settings.sleepMode);
  prefs.putUShort("slpS", settings.sleepAfterS);
  prefs.putUChar("indMode", settings.statusLedMode);
  prefs.putUShort("indS", settings.statusLedAfterS);

  saveLedSettings();
}

// EQ sliders and MQTT commands apply immediately, but store only the final
// configuration after a quiet interval. Restore and broker setup save at once.
void saveAudioSettings(bool deferred = false) {
  if (deferred) {
    audioDirty = true;
    audioDirtyAt = millis();
    return;
  }
  bool saved = prefs.putBytes("eq", &settings.eq, sizeof(settings.eq)) == sizeof(settings.eq);
  saved &= prefs.putBytes("voice", &settings.voice, sizeof(settings.voice)) == sizeof(settings.voice);
  saved &= prefs.putString("voiceDev", settings.voiceDevices) == settings.voiceDevices.length();
  saved &= prefs.putBytes("haCfg", &settings.ha, sizeof(settings.ha)) == sizeof(settings.ha);
  saved &= prefs.putUChar("dfEq", settings.dfEq) == sizeof(settings.dfEq);
  audioDirty = !saved;
  // Retry a failed save after another quiet interval, never on every loop pass.
  if (!saved) audioDirtyAt = millis();
}

// The ring has its own save schedule so colour-picker and MQTT bursts can
// update the live configuration without writing every intermediate value.
void saveLedSettings() {
  bool saved = prefs.putBool("ledOn", settings.leds.enabled) == 1;
  saved &= prefs.putUChar("ledFx", settings.leds.effect) == 1;
  saved &= prefs.putUChar("ledBri", settings.leds.brightness) == 1;
  saved &= prefs.putUChar("ledSpd", settings.leds.speed) == 1;
  saved &= prefs.putUChar("ledRct", settings.leds.reactivity) == 1;
  saved &= prefs.putULong("ledCol", settings.leds.color) == sizeof(uint32_t);
  saved &= prefs.putULong("ledCol2", settings.leds.color2) == sizeof(uint32_t);
  saved &= prefs.putBool("ledIdle", settings.leds.idleOff) == 1;
  saved &= prefs.putUShort("ledIdleS", settings.leds.idleAfterS) == sizeof(uint16_t);
  ledsDirty = !saved;
  if (!saved) ledsDirtyAt = millis();
}

void serviceSettingsPersistence() {
  const uint32_t now = millis();
  if (ledsDirty && now - ledsDirtyAt >= LEDS_PERSIST_QUIET_MS) {
    saveLedSettings();
  }
  if (audioDirty && now - audioDirtyAt >= AUDIO_PERSIST_QUIET_MS) {
    saveAudioSettings();
  }
}

void flushSettingsPersistence() {
  if (ledsDirty) saveLedSettings();
  if (audioDirty) saveAudioSettings();
}

/*
 * A colour as the dashboard's <input type="color"> hands it over: "#rrggbb".
 * A plain integer is accepted too, because the serial console and any script
 * anyone writes against this API will reach for one. Anything unparseable
 * leaves the current colour alone rather than turning the ring black, which is
 * the failure mode a typo in a script would otherwise have.
 */
uint32_t parseColor(JsonVariantConst value, uint32_t fallback) {
  if (value.is<const char *>()) {
    String text = value.as<String>();
    text.trim();
    if (text.startsWith("#")) text.remove(0, 1);
    if (text.length() != 6) return fallback;
    char *end = nullptr;
    const unsigned long parsed = strtoul(text.c_str(), &end, 16);
    if (!end || *end) return fallback;
    return (uint32_t)parsed & 0xFFFFFFu;
  }
  if (value.is<uint32_t>()) return value.as<uint32_t>() & 0xFFFFFFu;
  return fallback;
}

String colorText(uint32_t color) {
  char buf[8];
  snprintf(buf, sizeof(buf), "#%06lX", (unsigned long)(color & 0xFFFFFFu));
  return String(buf);
}

struct WebSession { char token[65]; uint32_t expires; } sessions[4]{};
uint8_t nextSession;
uint32_t loginWindow, loginBlockedUntil;
uint8_t loginFailures;
String incomingJson;
bool incomingJsonReady;

String randomSecret() {
  char token[33];
  for (unsigned i = 0; i < 4; ++i) snprintf(token + i * 8, 9, "%08lx", (unsigned long)esp_random());
  return String(token);
}
bool sameOrigin() {
  String host = server.hostHeader(); host.toLowerCase();
  if (host.endsWith(":80")) host.remove(host.length() - 3);
  if (host != WiFi.localIP().toString() && host != WiFi.softAPIP().toString() &&
      host != settings.hostname && host != settings.hostname + ".local") return false;
  String origin = server.header("Origin");
  if (server.header("Sec-Fetch-Site") == "cross-site") return false;
  return !origin.length() || origin == String("http://") + server.hostHeader();
}
bool authenticated() {
  if (!sameOrigin()) return false;
  String authorization = server.header("Authorization");
  if (authorization.startsWith("Bearer ")) {
    authorization.remove(0, 7);
    if (authorization.length() != 64) return false;
    for (const auto &session : sessions) {
      if ((int32_t)(session.expires - millis()) <= 0) continue;
      uint8_t mismatch = 0;
      for (unsigned i = 0; i < 64; ++i) mismatch |= authorization[i] ^ session.token[i];
      if (!mismatch) return true;
    }
    return false;
  }
  const uint32_t now = millis();
  if ((int32_t)(loginBlockedUntil - now) > 0) return false;
  if (now - loginWindow > 60000) { loginWindow = now; loginFailures = 0; }
  if (server.authenticate("admin", settings.adminPassword.c_str())) { loginFailures = 0; return true; }
  if (++loginFailures >= 8) { loginBlockedUntil = now + 30000; loginFailures = 0; }
  return false;
}

template <typename T>
void sendJson(const T &doc, int code = 200) {
  String body;
  serializeJson(doc, body);
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", body);
}

void sendError(int code, const String &message) {
  JsonDocument doc;
  doc["ok"] = false;
  doc["error"] = message;
  sendJson(doc, code);
}

// A plain 401, deliberately without a WWW-Authenticate challenge.
//
// The dashboard has its own sign-in modal and sends the Basic header itself.
// Adding the challenge makes the browser stack its native password dialog on
// top of ours for the same request, and cancelling that dialog reads as a
// failed login -- "admin does not work, it just asks again".
bool requireAuth() {
  if (authenticated()) return true;
  sendError(401, "Sign in required");
  return false;
}

bool readBody(JsonDocument &doc) {
  if (!incomingJsonReady && !server.hasArg("plain")) {
    sendError(400, "Missing JSON request body");
    return false;
  }
  const DeserializationError error = deserializeJson(doc, incomingJsonReady ? incomingJson : server.arg("plain"), DeserializationOption::NestingLimit(8));
  if (error) {
    sendError(400, String("Invalid JSON: ") + error.c_str());
    return false;
  }
  return true;
}

const char *playbackName(PsPlayback playback) {
  switch (playback) {
    case PS_PLAYING: return "playing";
    case PS_PAUSED: return "paused";
    case PS_SEEKING: return "seeking";
    default: return "stopped";
  }
}

/*
 * Restarting, from a task that cannot be blocked.
 *
 * This used to be a deadline checked in management_loop(), which works right up
 * until the Arduino loop task is the thing that is stuck -- and then the OLED
 * sits on its last frame and the restart the dashboard promised never arrives.
 * A restart is exactly the wrong thing to make conditional on the health of the
 * task asking for it.
 *
 * So it gets its own task at a priority above everything this firmware runs,
 * doing nothing but sleeping and then resetting. esp_restart() rather than
 * ESP.restart(): the Arduino wrapper stops the Bluetooth controller on the way
 * out, which is both unnecessary here and one more thing that can block.
 */
void rebootTask(void *arg) {
  vTaskDelay(pdMS_TO_TICKS((uint32_t)(uintptr_t)arg));
  LOGFLUSH();
  esp_restart();
}

void scheduleReboot(uint32_t delayMs) {
  if (rebootPending) return;
  // The reset task can run before a deferred save's quiet interval expires.
  flushSettingsPersistence();
  rebootPending = true;
  if (xTaskCreate(rebootTask, "reboot", 2048, (void *)(uintptr_t)delayMs,
                  configMAX_PRIORITIES - 2, nullptr) != pdPASS) {
    // Nothing left to schedule it with, so take the delay in line and go.
    delay(delayMs);
    LOGFLUSH();
    esp_restart();
  }
}

String macString(const uint8_t *mac) {
  char out[18];
  snprintf(out, sizeof(out), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);
  return String(out);
}

bool parseMac(const String &text, esp_bd_addr_t out) {
  unsigned int b[6];
  if (sscanf(text.c_str(), "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3],
             &b[4], &b[5]) != 6) return false;
  for (int i = 0; i < 6; ++i) {
    if (b[i] > 255) return false;
    out[i] = (uint8_t)b[i];
  }
  return true;
}

void updateSet(const char *phase, const char *message, bool busy) {
  bool available;
  char tag[40];
  updatePhaseAt = millis();
  portENTER_CRITICAL(&updateMux);
  strlcpy(updateState.phase, phase, sizeof(updateState.phase));
  strlcpy(updateState.message, message, sizeof(updateState.message));
  updateState.busy = busy;
  available = updateState.available;
  strlcpy(tag, updateState.tag, sizeof(tag));
  portEXIT_CRITICAL(&updateMux);

  if (strcmp(phase, "checking") == 0) {
    ui_show_system_status(UI_STATUS_UPDATE, "Checking for update", message, -1, 0);
  } else if (strcmp(phase, "downloading") == 0) {
    ui_show_system_status(UI_STATUS_UPDATE, "Downloading firmware", message, 0, 0);
  } else if (strcmp(phase, "uploading") == 0) {
    ui_show_system_status(UI_STATUS_UPDATE, "Uploading firmware", message, 0, 0);
  } else if (strcmp(phase, "success") == 0) {
    ui_show_system_status(UI_STATUS_SUCCESS, "Firmware installed", message, 100, 0);
  } else if (strcmp(phase, "error") == 0) {
    ui_show_system_status(UI_STATUS_ERROR, "Update failed", message, -1, 9000);
  } else if (strcmp(phase, "ready") == 0) {
    ui_show_system_status(available ? UI_STATUS_UPDATE : UI_STATUS_SUCCESS,
                          available ? "Update available" : "Firmware current",
                          tag[0] ? tag : message, -1, 6500);
  }
}

void updateProgress(size_t done, size_t total) {
  portENTER_CRITICAL(&updateMux);
  updateState.done = (uint32_t)done;
  updateState.total = (uint32_t)total;
  char phase[16];
  strlcpy(phase, updateState.phase, sizeof(phase));
  portEXIT_CRITICAL(&updateMux);

  const int progress = total ? (int)((done * 100ULL) / total) : 0;
  ui_show_system_status(UI_STATUS_UPDATE,
                        strcmp(phase, "uploading") == 0 ? "Uploading firmware"
                                                         : "Installing firmware",
                        "Do not remove power", progress, 0);
}

UpdateState updateSnapshot() {
  UpdateState copy;
  portENTER_CRITICAL(&updateMux);
  memcpy(&copy, &updateState, sizeof(copy));
  portEXIT_CRITICAL(&updateMux);
  return copy;
}

void addUpdateJson(JsonObject obj) {
  const UpdateState u = updateSnapshot();
  obj["phase"] = u.phase;
  obj["message"] = u.message;
  obj["tag"] = u.tag;
  obj["releaseName"] = u.releaseName;
  obj["asset"] = u.assetName;
  obj["releaseUrl"] = u.releaseUrl;
  obj["done"] = u.done;
  obj["total"] = u.total;
  obj["available"] = u.available;
  obj["busy"] = u.busy;
}

bool globMatch(const char *pattern, const char *text) {
  while (*pattern) {
    if (*pattern == '*') {
      ++pattern;
      if (!*pattern) return true;
      while (*text) {
        if (globMatch(pattern, text)) return true;
        ++text;
      }
      return false;
    }
    if (*pattern != '?' && tolower((unsigned char)*pattern) !=
                               tolower((unsigned char)*text)) return false;
    if (!*text) return false;
    ++pattern;
    ++text;
  }
  return *text == 0;
}

bool isFirmwareAsset(const String &name) {
  String lower = name;
  lower.toLowerCase();
  // "factory" and "merged" images start with the bootloader at 0x1000, not with
  // the application. They pass the 0xE9 magic-byte check, so an OTA would
  // happily write one into the app slot and then fail to boot from it. Only a
  // plain application image belongs here.
  return lower.endsWith(".spk") && lower.indexOf("bootloader") < 0 &&
         lower.indexOf("partition") < 0 && lower.indexOf("littlefs") < 0 &&
         lower.indexOf("spiffs") < 0 && lower.indexOf("factory") < 0 &&
         lower.indexOf("merged") < 0;
}

String normalizedVersion(String value) {
  value.trim();
  // Anything ahead of the first digit is decoration -- "v2.3.0", "release-2.3.0"
  // and "firmware_2.3.0" are all the same release.
  while (value.length() && !isdigit((unsigned char)value[0])) value.remove(0, 1);
  return value;
}

/// One dotted component, advancing the cursor past it and its separator. Stops
/// at anything that is neither a digit nor a dot, so the "-rc1" in 2.3.0-rc1
/// reads as the end of the number.
long versionComponent(const char *&p) {
  if (!isdigit((unsigned char)*p)) return 0;
  long value = 0;
  while (isdigit((unsigned char)*p)) value = value * 10 + (*p++ - '0');
  if (*p == '.') ++p;
  return value;
}

/*
 * -1 if left is older than right, 0 if they are the same release, 1 if newer.
 *
 * This is what decides whether a release is an *update*. Comparing the strings
 * instead, as this used to, makes every release that is merely *different* look
 * installable -- so a speaker on 2.3.0 offers to "update" to the 2.0.2 that
 * happens to be latest on GitHub, and installing it is a silent downgrade.
 *
 * Missing components count as zero, so 2.3 and 2.3.0 are the same release, and
 * a pre-release suffix is ignored rather than ordered: 2.3.0-rc1 compares equal
 * to 2.3.0, which keeps a candidate build from being offered over the final.
 */
int compareVersions(const String &left, const String &right) {
  const String a = normalizedVersion(left);
  const String b = normalizedVersion(right);
  const char *pa = a.c_str();
  const char *pb = b.c_str();
  for (int i = 0; i < 4; ++i) {
    const long va = versionComponent(pa);
    const long vb = versionComponent(pb);
    if (va != vb) return va < vb ? -1 : 1;
  }
  return 0;
}

std::atomic<bool> githubJobActive{false};

struct GithubJob {
  bool install;
  String repo;
  String pattern;
  String token;
};

GithubJob *pendingGithubJob = nullptr;
uint32_t pendingGithubSince = 0;

struct GithubRelease {
  String tag;
  String name;
  String url;
  String assetName;
  String assetUrl;
  uint32_t assetSize;
};

// Transport failures are almost always about memory or the network, and the
// number alone says neither. The free-heap figure is what distinguishes "the
// CDN was unreachable" from "there was not enough room left for a handshake".
String heapNote() {
  return String(" (heap ") + (unsigned)ESP.getFreeHeap() + " B free)";
}

// Only github.com is entitled to the token.
bool isGithubHost(const String &url) {
  return url.startsWith("https://github.com/") ||
         url.startsWith("https://api.github.com/");
}

void prepareRequest(HTTPClient &http, const String &url, const String &token) {
  http.setUserAgent(String(APP_NAME) + "/" + FW_VERSION);
  // The default connect timeout is five seconds, which is a TCP handshake, a
  // TLS handshake and a certificate chain walk on a 240 MHz core -- comfortably
  // achievable, and comfortably missable on a slow uplink. Missing it looks
  // exactly like a refused connection.
  http.setConnectTimeout(20000);
  http.setTimeout(20000);
  // Nothing here reuses a connection: every request in this file goes to a
  // different host from the one before it.
  http.setReuse(false);
  http.addHeader("Accept-Encoding", "identity");
  static const char *headers[] = {"Transfer-Encoding", "Content-Encoding"};
  http.collectHeaders(headers, 2);
  if (token.length() && isGithubHost(url)) {
    http.addHeader("Authorization", "Bearer " + token);
  }
}

constexpr int MAX_REDIRECTS = 5;
constexpr int CONNECT_ATTEMPTS = 3;
struct UpdateClock {
  uint32_t now() { return millis(); }
  void idle() { delay(1); }
};
using GithubBody = UpdateBody<NetworkClient, UpdateClock>;

bool responseEncoding(HTTPClient &http, bool &chunked, String &error) {
  const String encoding = http.header("Content-Encoding");
  const String transfer = http.header("Transfer-Encoding");
  chunked = transfer.equalsIgnoreCase("chunked");
  if ((encoding.length() && !encoding.equalsIgnoreCase("identity")) ||
      (transfer.length() && !chunked && !transfer.equalsIgnoreCase("identity"))) {
    error = "Unsupported HTTP response encoding";
    return false;
  }
  return true;
}

bool retryHttpStatus(int code) {
  return code < 0 || code == 408 || code == 429 || code >= 500;
}

// ------------------------------------------------------------- metadata -----
bool fetchLatestReleaseOnce(const GithubJob &job, GithubRelease &out, String &error,
                            bool &retryable) {
  retryable = false;
  NetworkClientSecure tls;
  trustPublicRoots(tls);
  HTTPClient http;
  const String api =
      "https://api.github.com/repos/" + job.repo + "/releases/latest";
  if (!http.begin(tls, api)) {
    error = "Could not initialize HTTPS";
    return false;
  }
  // Prefer an unchunked response, but decode chunked framing if sent anyway.
  http.useHTTP10(true);
  prepareRequest(http, api, job.token);
  http.addHeader("Accept", "application/vnd.github+json");
  http.addHeader("X-GitHub-Api-Version", "2022-11-28");

  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    retryable = retryHttpStatus(code);
    if (code == HTTP_CODE_NOT_FOUND) {
      error = "No releases found for " + job.repo;
    } else {
      error = "GitHub check failed: " + httpErrorText(code);
      if (code < 0) error += heapNote();
    }
    return false;
  }

  bool chunked = false;
  if (!responseEncoding(http, chunked, error)) return false;
  constexpr size_t metadataLimit = 256 * 1024;
  if (http.getSize() > (int)metadataLimit) {
    error = "GitHub metadata exceeds 256 KB limit";
    return false;
  }
  UpdateClock clock;
  GithubBody body(http.getStream(), clock, chunked ? -1 : http.getSize(),
                  chunked, metadataLimit, 30000, 120000);
  JsonDocument filter;
  filter["tag_name"] = true;
  filter["name"] = true;
  filter["html_url"] = true;
  filter["assets"][0]["name"] = true;
  filter["assets"][0]["browser_download_url"] = true;
  filter["assets"][0]["size"] = true;
  JsonDocument release;
  const DeserializationError jsonError = deserializeJson(
      release, body, DeserializationOption::Filter(filter));
  if (jsonError) {
    retryable = jsonError == DeserializationError::IncompleteInput ||
                jsonError == DeserializationError::EmptyInput;
    error = body.error() ? String(body.error())
                        : String("Could not parse GitHub metadata: ") + jsonError.c_str();
    return false;
  }
  // ArduinoJson stops at the closing brace. Require the entire HTTP body,
  // including the final chunk/trailers, before trusting that result.
  int tail;
  while ((tail = body.read()) >= 0) {
    if (tail != ' ' && tail != '\r' && tail != '\n' && tail != '\t') {
      error = "Unexpected data after GitHub metadata";
      return false;
    }
  }
  if (!body.complete()) {
    retryable = true;
    error = body.error() ? body.error() : "Incomplete GitHub metadata response";
    return false;
  }
  http.end();
  tls.stop(); // Free TLS before copying the selected release strings.

  if (!release["tag_name"].is<const char *>() ||
      !release["assets"].is<JsonArray>()) {
    error = "GitHub release metadata is missing its tag or assets";
    return false;
  }

  out.tag = release["tag_name"] | "";
  out.name = release["name"] | out.tag;
  out.url = release["html_url"] | "";
  out.assetSize = 0;
  for (JsonObject asset : release["assets"].as<JsonArray>()) {
    const String candidate = asset["name"] | "";
    if (isFirmwareAsset(candidate) &&
        globMatch(job.pattern.c_str(), candidate.c_str())) {
      out.assetName = candidate;
      out.assetUrl = asset["browser_download_url"] | "";
      out.assetSize = asset["size"] | 0;
      break;
    }
  }
  if (!out.assetUrl.startsWith("https://") || !out.assetSize) {
    error = "No release firmware matched the asset pattern";
    return false;
  }
  return true;
}

bool fetchLatestRelease(const GithubJob &job, GithubRelease &out, String &error) {
  for (int attempt = 1; attempt <= CONNECT_ATTEMPTS; ++attempt) {
    bool retryable = false;
    out = GithubRelease{};
    if (fetchLatestReleaseOnce(job, out, error, retryable)) return true;
    if (!retryable || attempt == CONNECT_ATTEMPTS) return false;
    // The failed request's TLS context and JSON documents are already gone.
    updateSet("checking", "GitHub response interrupted; retrying", true);
    delay(500 * attempt);
  }
  return false;
}

// -------------------------------------------------------------- install -----
bool flashFromStream(HTTPClient &http, size_t expectedSize, String &error,
                     bool &retryable) {
  bool chunked = false;
  if (!responseEncoding(http, chunked, error)) return false;
  const int contentLength = http.getSize();
  if (!expectedSize || expectedSize > ESP.getFreeSketchSpace() + 172u ||
      (!chunked && contentLength >= 0 && (size_t)contentLength != expectedSize)) {
    error = "Firmware response size does not match the release package";
    return false;
  }
  UpdateClock clock;
  GithubBody body(http.getStream(), clock, chunked ? -1 : contentLength,
                  chunked, expectedSize, 30000, 600000);
  ota_package_begin();
  updateProgress(0, expectedSize);
  uint8_t block[1024];
  size_t received = 0;
  for (;;) {
    const size_t n = body.readBytes(reinterpret_cast<char *>(block), sizeof(block));
    if (n) {
      if (!ota_package_write(block, n)) {
        error = ota_package_error();
        ota_package_abort();
        return false; // Invalid signatures/images are never retried.
      }
      received += n;
      updateProgress(received, expectedSize);
      delay(1);
    }
    if (n < sizeof(block)) break;
  }
  if (!body.complete() || received != expectedSize) {
    error = body.error() ? body.error() : "Firmware transfer ended early";
    retryable = true;
    ota_package_abort();
    return false;
  }
  // Only select the new boot partition after the complete signed image arrived.
  if (!ota_package_end()) {
    error = ota_package_error(); ota_package_abort(); return false;
  }
  return true;
}

bool downloadAndFlashOnce(const String &startUrl, const String &token,
                          size_t expectedSize, String &error, bool &retryable) {
  retryable = false;
  String url = startUrl;
  for (int hop = 0; hop <= MAX_REDIRECTS; ++hop) {
    // Each redirect gets its own TLS context. No two sessions coexist.
    NetworkClientSecure tls;
    trustPublicRoots(tls);
    HTTPClient http;
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    if (!http.begin(tls, url)) {
      error = "Could not initialize firmware download";
      return false;
    }
    prepareRequest(http, url, token);
    http.addHeader("Accept", "application/octet-stream");
    const int code = http.GET();
    if (code == HTTP_CODE_MOVED_PERMANENTLY || code == HTTP_CODE_FOUND ||
        code == HTTP_CODE_SEE_OTHER || code == HTTP_CODE_TEMPORARY_REDIRECT ||
        code == HTTP_CODE_PERMANENT_REDIRECT) {
      const String next = http.getLocation();
      if (!next.startsWith("https://")) {
        error = "Release download redirected off HTTPS";
        return false;
      }
      url = next;
      continue;
    }
    if (code == HTTP_CODE_OK)
      return flashFromStream(http, expectedSize, error, retryable);
    retryable = retryHttpStatus(code);
    error = "Firmware download failed: " + httpErrorText(code);
    if (code < 0) error += heapNote();
    return false;
  }
  error = "Release download redirected too many times";
  return false;
}

bool downloadAndFlash(const String &startUrl, const String &token,
                      size_t expectedSize, String &error) {
  for (int attempt = 1; attempt <= CONNECT_ATTEMPTS; ++attempt) {
    bool retryable = false;
    if (downloadAndFlashOnce(startUrl, token, expectedSize, error, retryable)) return true;
    if (!retryable || attempt == CONNECT_ATTEMPTS) return false;
    // Restart from GitHub for a fresh signed redirect URL and a fresh OTA write.
    updateSet("downloading", "Download interrupted; restarting transfer", true);
    delay(500 * attempt);
  }
  return false;
}

// TLS needs two separate record buffers, not one 45 KB allocation. Probe
// both simultaneously in byte-addressable internal RAM, with headroom for
// the certificate chain, network and dashboard. Run inside the worker so its
// 16 KB stack is already accounted for. This is admission, not a guarantee:
// the real handshake still handles allocation failure normally.
bool githubTlsMemoryAvailable() {
  constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  constexpr size_t inputBytes = MBEDTLS_SSL_IN_CONTENT_LEN + 2048;
  constexpr size_t outputBytes = MBEDTLS_SSL_OUT_CONTENT_LEN + 2048;
  constexpr size_t reserveBytes = 28000;
  const size_t freeBytes = heap_caps_get_free_size(caps);
  const size_t largest = heap_caps_get_largest_free_block(caps);
  bool fits = false;
  if (freeBytes >= inputBytes + outputBytes + reserveBytes) {
    void *input = heap_caps_malloc(inputBytes, caps);
    void *output = input ? heap_caps_malloc(outputBytes, caps) : nullptr;
    fits = input && output && heap_caps_get_free_size(caps) >= reserveBytes;
    heap_caps_free(output);
    heap_caps_free(input);
  }
  if (!fits) {
    // Keep the recovery advice inside UpdateState's 128-byte message buffer.
    char message[128];
    snprintf(message, sizeof(message),
             "TLS memory low (%u B free, %u B block). Stop audio and retry, "
             "or upload firmware locally.",
             (unsigned)freeBytes, (unsigned)largest);
    updateSet("error", message, false);
  }
  return fits;
}

// ------------------------------------------------------------------ job -----
void runGithubJob(const GithubJob &job) {
  updateSet("checking", "Waiting for audio memory to be released", true);
  updateProgress(0, 0);

  const uint32_t waitingSince = millis();
  while (!net_radio_update_ready()) {
    if (millis() - waitingSince >= 45000) {
      updateSet("error", "Audio did not stop in time; retry the update", false);
      return;
    }
    delay(20);
  }
  if (!githubTlsMemoryAvailable()) return;
  updateSet("checking", "Contacting GitHub releases", true);

  GithubRelease release;
  String error;
  if (!fetchLatestRelease(job, release, error)) {
    updateSet("error", error.c_str(), false);
    return;
  }

  portENTER_CRITICAL(&updateMux);
  strlcpy(updateState.tag, release.tag.c_str(), sizeof(updateState.tag));
  strlcpy(updateState.releaseName, release.name.c_str(), sizeof(updateState.releaseName));
  strlcpy(updateState.assetName, release.assetName.c_str(), sizeof(updateState.assetName));
  strlcpy(updateState.releaseUrl, release.url.c_str(), sizeof(updateState.releaseUrl));
  updateState.total = release.assetSize;
  // Strictly newer, never merely different: see compareVersions().
  const bool available = compareVersions(release.tag, FW_VERSION) > 0;
  updateState.available = available;
  portEXIT_CRITICAL(&updateMux);

  if (!job.install) {
    updateSet("ready",
              available ? "A newer firmware release is available"
                        : "Firmware is up to date",
              false);
    return;
  }

  // The dashboard disables its own button, but the endpoint is reachable
  // without it and a downgrade is not a thing this speaker does: the OTA writer
  // would happily flash an older image, and whatever settings that firmware
  // does not understand would be the owner's problem afterwards.
  if (!available) {
    const String refusal = String("Release ") + release.tag +
                           " is not newer than " + FW_VERSION +
                           "; downgrading is not allowed";
    updateSet("error", refusal.c_str(), false);
    return;
  }

  updateSet("downloading", "Downloading and verifying firmware", true);
  if (sink && sink->is_connected()) sink->pause();
  LOGF("[ota] installing %s (%s, %u B, heap %u)\n",
                release.tag.c_str(), release.assetName.c_str(),
                (unsigned)release.assetSize, (unsigned)ESP.getFreeHeap());

  // The dashboard already owns fixed-size copies of these fields. Only the
  // asset URL and size are needed while the next TLS session and OTA writer run.
  release.tag = String();
  release.name = String();
  release.url = String();
  release.assetName = String();
  if (!githubTlsMemoryAvailable()) return;

  if (!downloadAndFlash(release.assetUrl, job.token, release.assetSize, error)) {
    LOGF("[ota] %s\n", error.c_str());
    updateSet("error", error.c_str(), false);
    return;
  }

  updateSet("success", "Update installed; restarting", false);
  scheduleReboot(1800);
}

void githubTask(void *raw) {
  // Every object this job touches has to be destroyed before vTaskDelete(),
  // which never returns and so never unwinds the stack. Leaving a TLS context
  // or a JSON document behind on each check is how a board that updated fine
  // when it was fresh runs out of heap for a handshake three checks later.
  {
    std::unique_ptr<GithubJob> job((GithubJob *)raw);
    runGithubJob(*job);
  }
  // Keep ownership until all TLS/JSON objects have been destroyed. On success
  // leave services parked until the scheduled reboot.
  if (strcmp(updateSnapshot().phase, "success") != 0) {
    net_radio_update_pause(false);
    githubJobActive.store(false);
  }
  vTaskDelete(nullptr);
}


// Control-task service: do not reserve a 16 KB TLS worker stack until the radio
// has released its decoder, TLS session and buffers. A stop request alone is
// asynchronous and those allocations can still be live when the API returns.
void servicePendingGithubJob() {
  if (!pendingGithubJob) return;
  const bool ready = net_radio_update_ready();
  if (!ready && millis() - pendingGithubSince < 45000) return;
  GithubJob *job = pendingGithubJob;
  pendingGithubJob = nullptr;
  if (ready && xTaskCreatePinnedToCore(githubTask, "github_ota", 16384, job,
                                     1, nullptr, 0) == pdPASS) return;
  delete job;
  net_radio_update_pause(false);
  githubJobActive.store(false);
  updateSet("error", ready ? "Could not start update task"
                           : "Audio did not stop in time; retry the update", false);
}

bool startGithubJob(bool install) {
  if (!radio_mode_has_wifi(radioMode)) {
    updateSet("error", "Updates are disabled in Bluetooth mode", false);
    return false;
  }
  const UpdateState u = updateSnapshot();
  if (u.busy || githubJobActive.load()) return false;
  if (WiFi.status() != WL_CONNECTED) {
    updateSet("error", "Internet connection required", false);
    return false;
  }
  if (settings.githubRepo.indexOf('/') <= 0 || settings.githubAsset.length() == 0) {
    updateSet("error", "Configure owner/repository and an asset pattern first", false);
    return false;
  }
  githubJobActive.store(true);
  updateSet("checking", "Stopping audio and preparing update", true);
  net_radio_update_pause(true);
  product_noise_stop();
  voice_silence();
  if (sink && sink->is_connected()) sink->pause();
  // These services belong to the control task. Stop them here, not in the
  // worker, and their loops will reconnect after update ownership is released.
  dlna_stop();
  ha_loop();
  GithubJob *job = new (std::nothrow) GithubJob{
      install, settings.githubRepo, settings.githubAsset, settings.githubToken};
  if (!job) {
    net_radio_update_pause(false);
    githubJobActive.store(false);
    updateSet("error", "Could not allocate update job", false);
    return false;
  }
  pendingGithubJob = job;
  pendingGithubSince = millis();
  return true;
}

// Where a failed join actually fails.
//
// "Cannot connect to this network" is all a phone will tell you, and the three
// causes look identical from the outside. These events separate them:
//   nothing logged at all      -> association never completed. The radio was
//                                 off channel or too busy (see the setup window
//                                 below), or the client is out of range.
//   joined then left, reason 15 -> WPA2 four-way handshake timed out. Wrong
//                                 password, or the AP could not answer in time.
//   joined but no lease         -> the DHCP server could not allocate. Look at
//                                 the free-heap figure logged at AP start.
void onWifiEvent(arduino_event_id_t event, arduino_event_info_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_AP_STACONNECTED: {
      const uint8_t *m = info.wifi_ap_staconnected.mac;
      apClients = WiFi.softAPgetStationNum();
      status_led_blip(2);
      LOGF("[ap] joined %s (aid %u, %u client%s)\n",
                    macString(m).c_str(), info.wifi_ap_staconnected.aid,
                    apClients, apClients == 1 ? "" : "s");
      break;
    }
    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED: {
      const uint8_t *m = info.wifi_ap_stadisconnected.mac;
      apClients = WiFi.softAPgetStationNum();
      LOGF("[ap] left %s (reason %u, %u client%s)\n",
                    macString(m).c_str(), info.wifi_ap_stadisconnected.reason,
                    apClients, apClients == 1 ? "" : "s");
      break;
    }
    // Station side. WIFI_REASON_BEACON_TIMEOUT (200) or NO_AP_FOUND (201)
    // after a working connection means the radio lost the router rather than
    // the credentials being wrong; AUTH_FAIL (202) / 4WAY_HANDSHAKE_TIMEOUT
    // (15) means they are.
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      LOGF("[sta] associated with %s on channel %u\n",
                    settings.ssid.c_str(),
                    info.wifi_sta_connected.channel);
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
      const uint8_t reason = info.wifi_sta_disconnected.reason;
      LOGF("[sta] disconnected: %s (%u)\n",
                    WiFi.disconnectReasonName((wifi_err_reason_t)reason),
                    reason);
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      LOGF("[sta] address %s\n",
                    IPAddress(info.got_ip.ip_info.ip.addr).toString().c_str());
      break;
    case ARDUINO_EVENT_WIFI_STA_LOST_IP:
      LOGLN("[sta] lost the DHCP lease");
      break;
    case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED:
      LOGF("[ap] lease %s\n",
                    IPAddress(info.wifi_ap_staipassigned.ip.addr).toString().c_str());
      break;
    default:
      break;
  }
}

// Stop the station half from stealing the radio.
//
// The ESP32 has one transceiver on one channel. In AP_STA the SoftAP is dragged
// along wherever the station goes, and the Arduino core retries a failed
// station connection forever: STA.cpp's disconnect handler fires
// disconnect() + connect() on every failure, and each connect() sweeps the
// band. During those sweeps the SoftAP is off channel, so a client that saw the
// beacon gets no reply to its authentication or association frame and gives up.
// The channel argument to softAP() cannot help: the station half decides the
// channel.
void parkStation() {
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  staRetryStartedAt = 0;
  staRetryAt = millis() + STA_RETRY_PERIOD_MS;
}

void startAccessPoint() {
  if (apRunning || (apExpired && !settings.apAlways)) return;

  // AP_STA is only worth its cost when the station is actually associated --
  // then the channel is settled and the AP simply shares it. Any other time the
  // setup AP is the interface people need to reach, so give it the radio alone.
  const bool stationUp = WiFi.status() == WL_CONNECTED;
  if (stationUp) {
    WiFi.mode(WIFI_AP_STA);
  } else {
    parkStation();
    WiFi.mode(WIFI_AP);
  }

  apName = defaultApName();
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1),
                    IPAddress(255, 255, 255, 0));
  // 20 MHz only. HT40 in the 2.4 GHz band buys nothing for a config page and is
  // a known way to lose clients that will not associate to a 40 MHz AP.
  WiFi.softAPbandwidth(WIFI_BW_HT20);
  apRunning = WiFi.softAP(apName.c_str(), settings.apPassword.c_str(), 1, 0, 4);

  if (!apRunning) {
    LOGF("[web] setup AP failed to start (heap %u)\n",
                  (unsigned)ESP.getFreeHeap());
    return;
  }

  apOpenedAt = millis();
  apClients = 0;
  // 300 ms beacons instead of the 100 ms default. A config page does not need
  // to be discovered three times a second, and the two thirds of beacon airtime
  // this gives back is airtime Bluetooth can use -- the difference between an
  // access point that coexists with A2DP and one that fights it.
  wifi_config_t apConf;
  if (esp_wifi_get_config(WIFI_IF_AP, &apConf) == ESP_OK) {
    apConf.ap.beacon_interval = AP_BEACON_INTERVAL_MS;
    esp_wifi_set_config(WIFI_IF_AP, &apConf);
  }
  startResponder();  // http://<hostname>.local works on the setup network too
  const String oled = apName + " / " + settings.apPassword + " / " +
                      WiFi.softAPIP().toString();
  ui_show_system_status(UI_STATUS_NETWORK, "Setup Wi-Fi", oled.c_str(), -1,
                        12000);
  LOGF("[web] setup AP: %s / %s -> http://%s (ch %d, heap %u)\n",
                apName.c_str(), settings.apPassword.c_str(),
                WiFi.softAPIP().toString().c_str(), WiFi.channel(),
                (unsigned)ESP.getFreeHeap());
  // Said out loud because this is precisely the state in which the dashboard
  // cannot be used to explain itself: no network, no address, and an owner who
  // has to be told the hotspot exists before they can be told anything else.
  voice_say(VOICE_WIFI_SETUP, VOICE_CAT_CONNECTION);

}

// The recovery access point has done its job once the station is back. Leaving
// it up costs a permanent AP_STA mode, a degraded access point nobody can join
// while Bluetooth runs, and a second network for the user to trip over.
void stopAccessPoint(const char *why) {
  if (!apRunning) return;
  apRunning = false;
  apClients = 0;
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  LOGF("[web] setup AP stopped (%s)\n", why);
}

// Periodic, deliberate station retry while the setup AP is serving. Auto
// reconnect stays off; one attempt every couple of minutes costs the AP a few
// seconds off channel instead of making it permanently unreachable, and no
// attempt is made at all while somebody is associated to the AP.
void serviceStationRetry() {
  if (!apRunning || !settings.ssid.length()) return;

  if (staRetryStartedAt) {
    if (WiFi.status() == WL_CONNECTED) {
      staRetryStartedAt = 0;
      return;
    }
    if (millis() - staRetryStartedAt > STA_RETRY_WINDOW_MS) {
      staRetryStartedAt = 0;
      WiFi.disconnect(false, false);
      WiFi.mode(WIFI_AP);
      staRetryAt = millis() + STA_RETRY_PERIOD_MS;
    }
    return;
  }

  if (WiFi.status() == WL_CONNECTED) return;
  if (!staRetryAt || (int32_t)(millis() - staRetryAt) < 0) return;
  staRetryAt = millis() + STA_RETRY_PERIOD_MS;
  if (apClients) return;  // somebody is configuring; do not go off channel

  staRetryStartedAt = millis();
  WiFi.mode(WIFI_AP_STA);
  WiFi.begin(settings.ssid.c_str(), settings.wifiPassword.c_str());
}

/*
 * The check that runs by itself, once, after the speaker comes up.
 *
 * It waits for the clock. A TLS handshake validates the server's certificate
 * against this clock, and until the first sync lands the clock is the build
 * stamp -- which on a board that has been in a drawer for a month reads as a
 * certificate that has not started yet, and fails the handshake exactly as if
 * the network were down. If SNTP cannot get out at all, the wait gives up after
 * a minute and tries anyway: a DS3231 or a recent NVS write may well have left
 * the clock good enough.
 */
constexpr uint32_t STARTUP_CHECK_SYNC_WAIT_MS = 60000;

void serviceStartupUpdateCheck() {
  if (!stationUpAt || WiFi.status() != WL_CONNECTED) return;
  if (settings.githubRepo.indexOf('/') <= 0) return;
  const UpdateState u = updateSnapshot();
  if (u.busy) return;  // a manual check is already running

  const bool synced = soft_clock_network_synced();
  if (startupCheckDone) {
    // One retry, and only this shape of it: the first attempt gave up waiting
    // for SNTP and went ahead on an unverified clock, it failed, and the sync
    // has since landed. That is precisely the failure a correct clock fixes.
    if (startupCheckHadClock || !synced) return;
    if (strcmp(u.phase, "error") != 0) return;
  } else if (!synced && millis() - stationUpAt < STARTUP_CHECK_SYNC_WAIT_MS) {
    return;
  }

  /*
   * Wait for the radio, rather than racing it.
   *
   * Autostart fires twelve seconds after the station gets an address, and SNTP
   * usually lands somewhere near the same moment -- so without this the boot
   * update check and the first stream reach for the same forty kilobytes
   * together. Neither is urgent; the check is retried on the next boot and by
   * the dashboard's own button.
   */
  if (net_radio_running()) {
    RadioStatus r;
    net_radio_snapshot(&r);
    if (r.state != RADIO_IDLE && r.state != RADIO_ERROR) return;
  }

  startupCheckDone = true;
  startupCheckHadClock = synced;
  LOGF("[ota] startup update check (clock %s)\n",
                soft_clock_source_name());
  startGithubJob(false);
}

void handleStatus() {
  if (!requireAuth()) return;
  PlayerInfo p;
  ps_snapshot(&p);
  JsonDocument doc;
  doc["ok"] = true;
  product_status(doc["product"].to<JsonObject>());
  JsonObject fw = doc["firmware"].to<JsonObject>();
  fw["version"] = FW_VERSION;
  fw["health"] = ota_health_state();
  fw["built"] = String(__DATE__) + " " + __TIME__;
  fw["runningPartition"] = esp_ota_get_running_partition()->label;
  fw["nextPartition"] = esp_ota_get_next_update_partition(nullptr)->label;
  fw["freeOtaBytes"] = ESP.getFreeSketchSpace();

  JsonObject system = doc["system"].to<JsonObject>();
  system["chip"] = ESP.getChipModel();
  system["cores"] = ESP.getChipCores();
  system["cpuMHz"] = ESP.getCpuFreqMHz();
  /*
   * Internal heap, named as such.
   *
   * ESP.getFreeHeap() is heap_caps_get_free_size(MALLOC_CAP_INTERNAL) -- it has
   * never counted external RAM. That was fine while no board had any. On a
   * WROVER, showing this number alone under a heading that says "memory" is how
   * a dashboard tells somebody with 8 MB fitted that they are low on it.
   *
   * The old keys keep their names and their meaning so a cached page still
   * works; the PSRAM figures sit alongside, and the dashboard shows both.
   */
  system["heapFree"] = ESP.getFreeHeap();
  system["heapMin"] = ESP.getMinFreeHeap();
  system["heapMaxBlock"] = ESP.getMaxAllocHeap();
  const BoardCaps &bc = board_caps();
  JsonObject psram = system["psram"].to<JsonObject>();
  psram["present"] = bc.psram_ok;
  if (bc.psram_ok) {
    psram["physical"] = bc.psram_physical_bytes;
    psram["mapped"] = bc.psram_mapped_bytes;
    psram["free"] = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    psram["maxBlock"] = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  }
  system["flashBytes"] = ESP.getFlashChipSize();
  system["uptimeMs"] = millis();
  system["resetReason"] = (int)esp_reset_reason();

  /*
   * The speaker's own wall clock. Sent as a UTC epoch plus the stored offset
   * rather than as formatted text: the dashboard polls every two seconds, and a
   * clock that only moves when a poll lands looks broken. With the epoch and
   * the moment it arrived, the page can tick the seconds by itself between
   * polls and still never drift away from the speaker.
   */
  system["epoch"] = (uint32_t)time(nullptr);
  system["tzOffsetMinutes"] = soft_clock_utc_offset_min();
  system["clockSource"] = soft_clock_source_name();
  system["clockTrusted"] = soft_clock_trusted();
  system["clock24h"] = soft_clock_use_24h();
  system["powerSaving"] = power_saving();

  JsonObject wifi = doc["wifi"].to<JsonObject>();
  wifi["connected"] = WiFi.status() == WL_CONNECTED;
  wifi["ssid"] = WiFi.status() == WL_CONNECTED ? WiFi.SSID() : "";
  wifi["rssi"] = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
  wifi["ip"] = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : "";
  wifi["hostname"] = settings.hostname;
  wifi["apRunning"] = apRunning;
  wifi["apSsid"] = apRunning ? apName : "";
  wifi["apIp"] = apRunning ? WiFi.softAPIP().toString() : "";
  wifi["apClients"] = apRunning ? WiFi.softAPgetStationNum() : 0;
  wifi["apChannel"] = apRunning ? WiFi.channel() : 0;
  wifi["radioMode"] = management_mode_name(radioMode);

  // Which radios this boot is running, so the dashboard can explain itself
  // rather than guessing from whether Bluetooth happens to be up.
  JsonObject mode = doc["mode"].to<JsonObject>();
  mode["id"] = (int)radioMode;
  mode["name"] = management_mode_name(radioMode);
  mode["wifi"] = radio_mode_has_wifi(radioMode);
  mode["bluetooth"] = radio_mode_has_a2dp(radioMode);
  mode["dfplayer"] = radio_mode_has_dfplayer(radioMode);
  // The mode is offerable only if the driver was compiled in. Reported rather
  // than assumed, so a -DDFPLAYER_ENABLED=0 build greys the button out instead
  // of rebooting into a mode with no audio source in it.
  mode["dfBuilt"] = DFPLAYER_ENABLED ? true : false;

  JsonObject bt = doc["bluetooth"].to<JsonObject>();
  bt["active"] = btActive;
  bt["connected"] = p.connected;
  bt["avrcp"] = p.avrc;
  bt["streaming"] = p.streaming;
  bt["device"] = p.peer;
  bt["address"] = p.connected ? macString(p.peer_addr) : "";
  bt["sampleRate"] = p.sample_rate;
  bt["connectedMs"] = p.connected ? millis() - p.connected_at : 0;

  JsonObject media = doc["media"].to<JsonObject>();
  media["title"] = p.title;
  media["artist"] = p.artist;
  media["album"] = p.album;
  media["genre"] = p.genre;
  media["track"] = p.track_num;
  media["trackCount"] = p.track_count;
  media["durationMs"] = p.track_ms;
  media["positionMs"] = ps_position_ms(p, millis());
  media["state"] = playbackName(p.playback);
  media["volume"] = p.volume;

  /*
   * DFPlayer mode only, and always present rather than appearing and
   * disappearing: the dashboard decides whether to draw the page from
   * `running`, and a key that comes and goes is harder to write against than
   * one that is always there and sometimes false.
   */
  JsonObject df = doc["dfplayer"].to<JsonObject>();
  df["running"] = df_player_running();
  if (df_player_running()) {
    DfStatus d;
    // A stale copy is reported as stale rather than dressed up as an offline
    // module: the dashboard leaves the last values on screen for one poll
    // instead of flashing "not answering" at a mutex that was merely busy.
    df["stale"] = !df_player_snapshot(&d);
    df["online"] = d.online;
    df["asleep"] = d.asleep;
    df["state"] = df_state_name(d.state);
    df["busy"] = d.busy;
    df["source"] = (int)d.source;
    df["sourceName"] = df_source_name(d.source);
    df["reported"] = (int)d.reported;
    df["sd"] = d.sdPresent;
    df["usb"] = d.usbPresent;
    df["flash"] = d.flashPresent;
    df["pc"] = d.pcLink;
    df["track"] = d.track;
    df["totalTracks"] = d.totalTracks;
    df["folders"] = d.folders;
    df["folder"] = d.folder;
    df["folderTracks"] = d.folderTracks;
    df["queriedFolder"] = d.queriedFolder;
    df["volume"] = d.volume;
    df["volumeMax"] = DF_VOLUME_MAX;
    df["eq"] = d.eq;
    df["eqName"] = df_eq_name(d.eq);
    df["loop"] = (int)d.loop;
    df["loopName"] = df_loop_name(d.loop);
    df["dac"] = d.dacOn;
    df["version"] = d.version;
    df["finished"] = d.finished;
    df["framesSent"] = d.framesSent;
    df["framesGood"] = d.framesGood;
    df["framesBad"] = d.framesBad;
    df["errors"] = d.errors;
    df["offlineEvents"] = d.offlineEvents;
    df["lastErrorCode"] = d.lastErrorCode;
    df["lastCommand"] = d.lastCommand;
    df["error"] = d.error;
    df["led"] = (int)d.ledMode;
    df["ledOn"] = d.ledOn;
    // Which of the module's own pins this board actually wired, so the hardware
    // buttons on the dashboard are only offered when they would do something.
    JsonObject pins = df["pins"].to<JsonObject>();
    pins["io1"] = df_player_pin_available(DF_PIN_IO1);
    pins["io2"] = df_player_pin_available(DF_PIN_IO2);
    pins["adkey1"] = df_player_pin_available(DF_PIN_ADKEY1);
    pins["adkey2"] = df_player_pin_available(DF_PIN_ADKEY2);
    pins["busy"] = PIN_DF_BUSY >= 0;
    pins["led"] = PIN_DF_LED >= 0;
    pins["usbDetect"] = PIN_DF_USB_DETECT >= 0;
  }

  // The battery is not mode-specific: it powers the whole speaker, so it is
  // reported in every mode, and `enabled` is false rather than absent when no
  // pack is wired.
  BatteryStatus b;
  battery_snapshot(&b);
  JsonObject bat = doc["battery"].to<JsonObject>();
  // "wired" is about the build, "enabled" about the setting. The dashboard needs
  // both: a board with no sense pin should not show a battery card at all, but a
  // board that has one and has the gauge switched off should show the card and
  // say where the switch is -- otherwise the feature leaves no trace of itself.
  bat["wired"] = PIN_BATTERY_SENSE >= 0;
  bat["enabled"] = b.enabled;
  bat["present"] = b.present;
  bat["state"] = battery_state_name(b.state);
  bat["percent"] = b.percent;
  bat["volts"] = serialized(String(b.volts, 3));
  bat["cellVolts"] = serialized(String(b.cellVolts, 3));
  bat["cells"] = b.cells;
  bat["low"] = b.low;
  bat["critical"] = b.critical;
  bat["charging"] = b.charging;
  bat["chargeDone"] = b.chargeDone;
  bat["chargePins"] = b.haveChargePins;
  bat["pinMillivolts"] = b.millivoltsAtPin;
  bat["samples"] = b.samples;
  bat["lowPercent"] = b.lowPercent;
  bat["criticalPercent"] = b.criticalPercent;

  JsonObject led = doc["leds"].to<JsonObject>();
  led["wired"] = LEDS_ENABLED && PIN_LEDS >= 0;
  led["present"] = leds_present();
  led["enabled"] = settings.leds.enabled;
  led["effect"] = settings.leds.effect;
  led["effectName"] = leds_effect_name(settings.leds.effect);
  led["hearingAudio"] = leds_hearing_audio();
  led["resting"] = leds_resting();
  led["idleSeconds"] = leds_idle_ms() / 1000;
  // led["outputErrors"] = leds_output_errors();
  // led["lastFrameMs"] = leds_last_frame_ms();
  // led["powerSaving"] = leds_power_saving();

  /*
   * The radio, the tone stack and the alarm all appear in the status rather
   * than only on their own pages, because all three are things the Overview
   * page has to be able to show at a glance: what is playing, whether the
   * sound is being shaped, and when the next alarm is. Their editable settings
   * stay on /api/settings.
   */
  /*
   * Only what the Overview draws.
   *
   * This document is fetched every two seconds for as long as anybody has the
   * dashboard open, and every field in it is built into a JsonDocument and then
   * serialised into a String -- so a field with no reader is not free, it is
   * heap churn thirty times a minute. The Sound, Home Assistant and Graphs
   * pages each fetch their own endpoint when they are open, and the full radio
   * detail lives in /api/radio for the same reason.
   */
  JsonObject radio = doc["radio"].to<JsonObject>();
  radio["available"] = net_radio_running();
  radio["modeHasWifi"] = radio_mode_has_wifi(radioMode);
  if (net_radio_running()) {
    RadioStatus r;
    net_radio_snapshot(&r);
    radio["state"] = net_radio_state_name(r.state);
    radio["name"] = r.name;
    radio["title"] = r.title;
    radio["bitrate"] = r.bitrate;
    radio["codec"] = r.codec;
    radio["buffer"] = r.bufferPercent;
    if (r.error[0]) radio["error"] = r.error;
  }

  AlarmStatus alarm;
  alarm_status(&alarm);
  JsonObject al = doc["alarm"].to<JsonObject>();
  al["state"] = alarm.state == ALARM_RINGING    ? "ringing"
                : alarm.state == ALARM_SNOOZED  ? "snoozed"
                                                : "idle";
  al["next"] = alarm.next;
  al["nextInSeconds"] = alarm.nextInSecs;
  al["snoozeLeftSeconds"] = alarm.snoozeLeftSecs;
  al["sleepRunning"] = alarm.sleepRunning;
  al["sleepLeftSeconds"] = alarm.sleepLeftSecs;
  al["sleepTotalSeconds"] = alarm.sleepTotalSecs;

  addUpdateJson(doc["update"].to<JsonObject>());
  sendJson(doc);
}

void handleAuth() {
  if (!requireAuth()) return;
  JsonDocument doc;
  doc["ok"] = true;
  doc["defaultPassword"] = settings.adminPassword == "admin";
  WebSession &session = sessions[nextSession++ % 4];
  String token = randomSecret() + randomSecret();
  strlcpy(session.token, token.c_str(), sizeof(session.token));
  session.expires = millis() + 8u * 60u * 60u * 1000u;
  doc["token"] = token;
  doc["expiresSeconds"] = 28800;
  sendJson(doc);
}

/*
 * Playback control, whichever source is running.
 *
 * Both paths answer the same verbs so the dashboard does not need a second set
 * of buttons: the Bluetooth one forwards them to the phone over AVRCP, this one
 * drives the module directly. Where they differ is what they can do -- the
 * YX5200 has no position, forwards or backwards, so fast forward and rewind are
 * refused with a reason rather than wired to something approximate -- and the
 * difference is reported rather than faked.
 */
/*
 * Which source a media action should be sent to.
 *
 * The radio wins when it is playing even in DFPlayer mode, because in that mode
 * both can make a sound and the one making it now is the one the buttons should
 * be driving. Otherwise it is whatever the radio mode's own source is.
 */
enum MediaTarget : uint8_t { MEDIA_NONE, MEDIA_RADIO, MEDIA_DF, MEDIA_BT };

MediaTarget mediaTarget() {
  if (net_radio_running()) {
    RadioStatus r;
    net_radio_snapshot(&r);
    // Connecting and reconnecting count as well as playing, so that a stop
    // press during a slow connect actually stops it rather than being sent to
    // a DFPlayer that is not the thing about to make a noise.
    if (r.state != RADIO_IDLE && r.state != RADIO_ERROR) return MEDIA_RADIO;
  }
  if (df_player_running()) return MEDIA_DF;
  if (btActive) return MEDIA_BT;
  // Wi-Fi mode with the radio stopped: it is the only source there is, so the
  // controls belong to it even though it is silent.
  if (net_radio_running()) return MEDIA_RADIO;
  return MEDIA_NONE;
}

bool mediaRadio(const String &action, int value) {
  if (action == "toggle" && time_shift_command("toggle", 0)) return true;
  if (action == "pause" && time_shift_command("pause", 0)) return true;
  if (action == "play" && time_shift_command("resume", 0)) return true;
  if (action == "rewind") return time_shift_command("rewind", 15);
  if (action == "forward") return time_shift_command("live", 0);
  if (action == "play") {
    // Not a toggle: "play" from an automation that has just turned the amplifier
    // on has to mean start, whatever the speaker was doing a moment ago.
    return net_radio_active() ? true : net_radio_toggle();
  }
  if (action == "pause" || action == "stop") {
    net_radio_stop();
    return true;
  }
  if (action == "toggle") return net_radio_toggle();
  if (action == "next") return net_radio_step_station(true);
  if (action == "previous") return net_radio_step_station(false);
  if (action == "volume") {
    if (value > 0) mutedFrom = (uint8_t)value;
    net_radio_set_volume((uint8_t)value);
    return true;
  }
  if (action == "mute") {
    net_radio_set_volume(net_radio_volume() ? 0 : (mutedFrom ? mutedFrom : 80));
    return true;
  }
  return false;  // seeking in a live stream is not a thing
}

bool mediaDfPlayer(const String &action, int value) {
  if (action == "play") return df_player_play();
  if (action == "pause") return df_player_pause();
  if (action == "toggle") return df_player_toggle();
  if (action == "stop") return df_player_stop();
  if (action == "next") return df_player_next();
  if (action == "previous") return df_player_previous();
  if (action == "volume") {
    if (value > 0) mutedFrom = (uint8_t)value;
    return df_player_set_volume((uint8_t)value);
  }
  if (action == "mute") {
    return df_player_set_volume(df_player_volume() ? 0 : (mutedFrom ? mutedFrom : 80));
  }
  return false;
}

bool mediaBluetooth(const String &action, int value) {
  if (!sink) return false;
  PlayerInfo p;
  ps_snapshot(&p);
  if (action == "volume") {
    if (value > 0) mutedFrom = (uint8_t)value;
    sink->set_volume((uint8_t)value);
    return true;
  }
  if (action == "mute") {
    if (p.volume) {
      mutedFrom = p.volume;
      sink->set_volume(0);
    } else {
      sink->set_volume(mutedFrom ? mutedFrom : 80);
    }
    return true;
  }
  if (!p.avrc) return false;
  if (action == "play") sink->play();
  else if (action == "pause") sink->pause();
  else if (action == "toggle") p.playback == PS_PLAYING ? sink->pause() : sink->play();
  else if (action == "stop") sink->stop();
  else if (action == "next") sink->next();
  else if (action == "previous") sink->previous();
  else if (action == "forward") sink->fast_forward();
  else if (action == "rewind") sink->rewind();
  else return false;
  return true;
}

void handleMedia() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;
  const String action = body["action"] | "";
  const int value = constrain(body["value"] | 0, 0, 127);

  static const char *const ACTIONS[] = {"play",     "pause", "toggle", "stop",
                                        "next",     "previous", "forward",
                                        "rewind",   "volume", "mute"};
  bool known = false;
  for (const char *candidate : ACTIONS) {
    if (action == candidate) known = true;
  }
  if (!known) {
    sendError(400, "Unknown media action");
    return;
  }

  const MediaTarget target = mediaTarget();
  if (target == MEDIA_NONE && !product_noise_active()) {
    sendError(409, radio_mode_has_dfplayer(radioMode)
                       ? "The DFPlayer driver did not start in this boot; check "
                         "the serial log."
                       : "Nothing is playing and no audio source is running in "
                         "this mode.");
    return;
  }

  if (management_media_action(action.c_str(), value)) {
    ha_publish_state();
    JsonDocument reply;
    reply["ok"] = true;
    reply["target"] = target == MEDIA_RADIO ? "radio"
                      : target == MEDIA_DF  ? "dfplayer"
                                            : "bluetooth";
    sendJson(reply);
    return;
  }

  // A refusal here is nearly always a capability the source does not have, and
  // saying which source refused is the difference between a useful message and
  // "it did not work".
  switch (target) {
    case MEDIA_RADIO:
      sendError(409, "A live radio stream has no track list and cannot seek. "
                     "Use the station controls instead.");
      break;
    case MEDIA_DF:
      if (action == "forward" || action == "rewind") {
        sendError(409, "The DFPlayer cannot seek within a track: it reports no "
                       "position and takes no seek command. Use next and "
                       "previous.");
      } else {
        sendError(503, "The DFPlayer command queue is full; the module is not "
                       "keeping up. Try again in a moment.");
      }
      break;
    default:
      sendError(409, "The connected device has no AVRCP control channel");
      break;
  }
}

void handleDevices() {
  if (!requireAuth()) return;
  PlayerInfo p;
  ps_snapshot(&p);
  JsonDocument doc;
  doc["ok"] = true;
  JsonArray devices = doc["devices"].to<JsonArray>();
  // Bluedroid is not running in Wi-Fi mode, so there is nothing to enumerate
  // and its API would fail anyway. Answer honestly rather than erroring.
  if (!btActive) {
    doc["unavailable"] = radio_mode_has_dfplayer(radioMode)
                             ? "DFPlayer mode runs no A2DP sink"
                             : "Bluetooth is off in Wi-Fi mode";
    sendJson(doc);
    return;
  }
  const int count = esp_bt_gap_get_bond_device_num();
  if (count > 0) {
    esp_bd_addr_t *list = (esp_bd_addr_t *)malloc((size_t)count * sizeof(esp_bd_addr_t));
    if (list) {
      int actual = count;
      if (esp_bt_gap_get_bond_device_list(&actual, list) == ESP_OK) {
        for (int i = 0; i < actual; ++i) {
          JsonObject item = devices.add<JsonObject>();
          const bool current = p.connected && memcmp(list[i], p.peer_addr, 6) == 0;
          item["address"] = macString(list[i]);
          item["name"] = current && p.peer[0] ? p.peer : "Paired device";
          item["connected"] = current;
          item["streaming"] = current && p.streaming;
        }
      }
      free(list);
    }
  }
  sendJson(doc);
}

void handleDeviceAction() {
  if (!requireAuth()) return;
  if (!btActive) {
    sendError(409, radio_mode_has_dfplayer(radioMode)
                       ? "DFPlayer mode runs no A2DP sink, so there are no "
                         "pairings to manage. Switch to Bluetooth mode first."
                       : "Bluetooth is off in Wi-Fi mode. Switch to Bluetooth "
                         "mode to manage devices from here.");
    return;
  }
  JsonDocument body;
  if (!readBody(body)) return;
  const String action = body["action"] | "";
  if (action == "disconnect") {
    sink->disconnect();
  } else if (action == "forget") {
    esp_bd_addr_t address;
    if (!parseMac(body["address"] | "", address)) {
      sendError(400, "Invalid Bluetooth address");
      return;
    }
    PlayerInfo p;
    ps_snapshot(&p);
    if (p.connected && memcmp(address, p.peer_addr, 6) == 0) sink->disconnect();
    const esp_err_t result = esp_bt_gap_remove_bond_device(address);
    if (result != ESP_OK) {
      sendError(500, String("Bluetooth stack error: ") + esp_err_to_name(result));
      return;
    }
  } else {
    sendError(400, "Unknown device action");
    return;
  }
  JsonDocument reply;
  reply["ok"] = true;
  sendJson(reply);
}

/*
 * Everything about the DFPlayer that is not a transport verb.
 *
 * One endpoint rather than a dozen, because the module's controls are a flat set
 * of independent settings and the dashboard sends whichever one the user
 * touched. Each action maps onto exactly one driver call; the driver does the
 * range checking, and a rejected value comes back as a 400 with the reason
 * rather than being silently clamped -- a track number the card does not have is
 * worth telling somebody about.
 */
/*
 * The folder index, as a page of its own.
 *
 * Deliberately not part of /api/status: it is up to ninety-nine numbers, it
 * only changes while a scan is running, and the status poll fires every two
 * seconds whether or not anybody is looking at the Media page. The browser asks
 * for this when it opens and again while a scan is in progress.
 *
 * Folders with no files are dropped rather than sent as zeroes -- a card with
 * three folders on it should not cost ninety-six entries of nothing.
 */
void handleDfLibrary() {
  if (!requireAuth()) return;
  if (!df_player_running()) {
    sendError(409, "The DFPlayer only runs in DFPlayer mode.");
    return;
  }
  DfStatus d;
  const bool read = df_player_snapshot(&d);

  uint16_t counts[DF_MAX_FOLDERS];
  df_player_folder_counts(counts, DF_MAX_FOLDERS);

  uint8_t done = 0, total = 0;
  const bool scanning = df_player_scanning(&done, &total);

  JsonDocument doc;
  doc["ok"] = true;
  doc["source"] = df_source_name(d.source);
  doc["online"] = read && d.online;
  doc["totalTracks"] = d.totalTracks;
  doc["reportedFolders"] = d.folders;
  doc["scanning"] = scanning;
  doc["scanned"] = df_player_scanned();
  doc["scanDone"] = done;
  doc["scanTotal"] = total;
  doc["track"] = d.track;
  doc["folder"] = d.folder;
  doc["busy"] = d.busy;

  uint16_t known = 0;
  JsonArray folders = doc["folders"].to<JsonArray>();
  for (uint8_t i = 0; i < DF_MAX_FOLDERS; ++i) {
    if (!counts[i]) continue;
    ++known;
    JsonObject entry = folders.add<JsonObject>();
    entry["folder"] = i + 1;
    entry["files"] = counts[i];
  }
  doc["knownFolders"] = known;
  sendJson(doc);
}

void handleDfPlayer() {
  if (!requireAuth()) return;
  if (!df_player_running()) {
    sendError(409, radio_mode_has_dfplayer(radioMode)
                       ? "The DFPlayer driver did not start; check the serial "
                         "log for a UART or memory failure."
                       : "The DFPlayer only runs in DFPlayer mode. Switch to it "
                         "under Radio mode on the Overview page.");
    return;
  }
  JsonDocument body;
  if (!readBody(body)) return;
  const String action = body["action"] | "";

  /*
    * `ok` is "the driver accepted it" and `failure` is why the *value* was
    * wrong. Keeping them apart matters for the error message: folding the range
    * test into the same expression made a full command queue report itself as
    * "track number must be between 1 and 2999", which is the least helpful
    * possible answer in the one place somebody is trying to work out what went
    * wrong. `bad` is set instead when the value itself is out of range.
    */
  bool ok = true;
  bool bad = false;
  String failure;

  if (action == "refresh") {
    ok = df_player_refresh();
  } else if (action == "source") {
    const String want = body["value"] | "";
    const DfSource source = want == "usb"     ? DF_SRC_USB
                            : want == "flash" ? DF_SRC_FLASH
                            : want == "aux"   ? DF_SRC_AUX
                            : want == "sd"    ? DF_SRC_SD
                                              : (DfSource)0;
    if (source == (DfSource)0) {
      sendError(400, "Source must be sd, usb, flash or aux");
      return;
    }
    ok = df_player_set_source(source);
  } else if (action == "track") {
    // Checked as an int before it is narrowed. Casting first turns 65537 into 1
    // and accepts it as track 1, which is a request nobody made.
    const int track = body["value"] | 0;
    bad = track < 1 || track > 2999;
    ok = bad || df_player_play_track((uint16_t)track);
    failure = "Track number must be between 1 and 2999";
  } else if (action == "folder") {
    const int folder = body["folder"] | 0;
    const int file = body["file"] | 0;
    bad = folder < 1 || folder > 99 || file < 1 || file > 255;
    ok = bad || df_player_play_folder((uint8_t)folder, (uint8_t)file);
    failure = "Folder must be 1-99 and track 1-255, matching the zero-padded "
              "names the module needs (/01/003.mp3)";
  } else if (action == "mp3") {
    const int track = body["value"] | 0;
    bad = track < 1 || track > 3000;
    ok = bad || df_player_play_mp3((uint16_t)track);
    failure = "The MP3 folder holds tracks 1-3000 (/MP3/0007.mp3)";
  } else if (action == "advert") {
    const int track = body["value"] | 0;
    bad = track < 1 || track > 3000;
    ok = bad || df_player_advertise((uint16_t)track);
    failure = "The ADVERT folder holds tracks 1-3000, and something has to be "
              "playing for an announcement to interrupt";
  } else if (action == "advertStop") {
    ok = df_player_advertise_stop();
  } else if (action == "volumeRaw") {
    ok = df_player_set_volume_raw(
        (uint8_t)constrain(body["value"] | 0, 0, (int)DF_VOLUME_MAX));
  } else if (action == "volumeStep") {
    ok = df_player_volume_step(body["up"] | true);
  } else if (action == "eq") {
    const int eq = body["value"] | -1;
    bad = eq < 0 || eq > 5;
    ok = bad || df_player_set_eq((uint8_t)eq);
    failure = "EQ must be 0-5 (normal, pop, rock, jazz, classic, bass)";
  } else if (action == "loop") {
    const String want = body["value"] | "off";
    const DfLoop loop = want == "track"    ? DF_LOOP_TRACK
                        : want == "folder" ? DF_LOOP_FOLDER
                        : want == "all"    ? DF_LOOP_ALL
                        : want == "random" ? DF_LOOP_RANDOM
                                           : DF_LOOP_OFF;
    // Only folder-repeat takes a folder, so only folder-repeat can be refused
    // for a bad one. A dashboard sending "folder": 0 alongside "loop off" was
    // being told to fix a field that mode never reads.
    const int folder = body["folder"] | 1;
    bad = loop == DF_LOOP_FOLDER && (folder < 1 || folder > 99);
    ok = bad || df_player_set_loop(loop, (uint8_t)(bad ? 1 : folder));
    failure = "Folder repeat needs a folder between 1 and 99";
  } else if (action == "dac") {
    ok = df_player_set_dac(body["value"] | true);
  } else if (action == "reset") {
    ok = df_player_reset();
  } else if (action == "standby") {
    ok = df_player_standby();
  } else if (action == "wake") {
    ok = df_player_wake();
  } else if (action == "scan") {
    ok = df_player_scan();
  } else if (action == "queryFolder") {
    const int folder = body["folder"] | 0;
    bad = folder < 1 || folder > 99;
    ok = bad || df_player_query_folder((uint8_t)folder);
    failure = "Folder must be between 1 and 99";
  } else if (action == "pin") {
    const String which = body["pin"] | "";
    const DfPin pin = which == "io1"      ? DF_PIN_IO1
                      : which == "io2"    ? DF_PIN_IO2
                      : which == "adkey1" ? DF_PIN_ADKEY1
                      : which == "adkey2" ? DF_PIN_ADKEY2
                                          : DF_PIN_COUNT;
    if (pin == DF_PIN_COUNT) {
      sendError(400, "Pin must be io1, io2, adkey1 or adkey2");
      return;
    }
    bad = !df_player_pin_available(pin);
    ok = bad || df_player_pulse(pin, body["long"] | false);
    failure = "That pin is not wired on this board; see hw_config.h";
  } else if (action == "led") {
    const String want = body["value"] | "auto";
    df_player_set_led(want == "on"      ? DF_LED_ON
                      : want == "off"   ? DF_LED_OFF
                      : want == "blink" ? DF_LED_BLINK
                                        : DF_LED_AUTO);
  } else if (action == "saveDefaults") {
    // The module keeps nothing across a power cycle, so "remember this" means
    // storing it here and sending it again at every boot.
    //
    // Which is exactly why a snapshot that is not a reading cannot be stored: a
    // timed-out copy is all zeroes, and writing it would set the next boot's
    // volume to 0 and its source to something the driver then silently
    // substitutes. Refuse and say so; the caller can try again.
    DfStatus d;
    if (!df_player_snapshot(&d)) {
      sendError(503, "Could not read the module's current settings just now. "
                     "Nothing was saved; try again in a moment.");
      return;
    }
    settings.dfSource = (uint8_t)d.source;
    settings.dfVolume = d.volume;
    settings.dfEq = d.eq;
    settings.dfLoop = (uint8_t)d.loop;
    if (d.folder) settings.dfLoopFolder = (uint8_t)d.folder;
    if (!body["autoplay"].isNull()) settings.dfAutoplay = body["autoplay"].as<bool>();
    saveSettings();
  } else {
    sendError(400, "Unknown DFPlayer action");
    return;
  }

  if (bad) {
    sendError(400, failure.length() ? failure : "That value is out of range");
    return;
  }
  if (!ok) {
    sendError(503, "The DFPlayer command queue is full; the module is not "
                   "keeping up. Try again in a moment.");
    return;
  }
  JsonDocument reply;
  reply["ok"] = true;
  sendJson(reply);
}

/*
 * Battery actions that are not settings.
 *
 * Calibration is the only interesting one, and it is here rather than in the
 * settings form because it is not a number the user knows -- it is a number
 * derived from one they can measure. Put a meter on the pack, type what it says,
 * and the trim that makes the firmware agree is computed and stored.
 */
void handleBattery() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;
  const String action = body["action"] | "";

  if (action == "calibrate") {
    const float actual = body["volts"] | 0.0f;
    const float trim = battery_calibration_for(actual);
    if (trim <= 0.0f) {
      sendError(400, "Cannot calibrate against that. Either nothing plausible "
                     "is on the sense pin, or the reading you gave is more than "
                     "twice what the divider suggests -- check the divider "
                     "ratio first.");
      return;
    }
    settings.batteryCalibration = trim;
    saveSettings();
    applyBatterySettings();
    JsonDocument reply;
    reply["ok"] = true;
    reply["calibration"] = serialized(String(trim, 4));
    sendJson(reply);
    return;
  }
  if (action == "refresh") {
    applyBatterySettings();  // re-samples as a side effect
    JsonDocument reply;
    reply["ok"] = true;
    sendJson(reply);
    return;
  }
  sendError(400, "Unknown battery action");
}

/*
 * The lighting.
 *
 * Every field is optional, so the dashboard can send just the one thing that
 * changed as a slider moves rather than the whole configuration each time.
 * Changes apply on the ring within a frame; the flash write is deferred, and
 * management_loop() makes it once the requests stop arriving.
 */
void handleLeds() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;

  LedConfig next = settings.leds;
  if (!body["enabled"].isNull()) next.enabled = body["enabled"].as<bool>();
  if (!body["effect"].isNull()) {
    const int effect = body["effect"].as<int>();
    if (effect < 0 || effect >= LED_FX_COUNT) {
      sendError(400, "Unknown lighting effect");
      return;
    }
    next.effect = (uint8_t)effect;
  }
  if (!body["brightness"].isNull()) {
    next.brightness = (uint8_t)constrain(body["brightness"].as<int>(), 0, 255);
  }
  if (!body["speed"].isNull()) {
    next.speed = (uint8_t)constrain(body["speed"].as<int>(), 0, 255);
  }
  if (!body["reactivity"].isNull()) {
    next.reactivity = (uint8_t)constrain(body["reactivity"].as<int>(), 0, 100);
  }
  next.color = parseColor(body["color"], next.color);
  next.color2 = parseColor(body["color2"], next.color2);
  if (!body["idleOff"].isNull()) next.idleOff = body["idleOff"].as<bool>();
  if (!body["idleAfterSeconds"].isNull()) {
    next.idleAfterS = (uint16_t)constrain(body["idleAfterSeconds"].as<int>(),
                                          (int)LED_IDLE_AFTER_S_MIN,
                                          (int)LED_IDLE_AFTER_S_MAX);
  }

  settings.leds = next;
  leds_configure(next);
  ledsDirty = true;
  ledsDirtyAt = millis();

  JsonDocument reply;
  reply["ok"] = true;
  reply["effectName"] = leds_effect_name(next.effect);
  reply["effectHint"] = leds_effect_hint(next.effect);
  reply["hearingAudio"] = leds_hearing_audio();
  reply["resting"] = leds_resting();
  sendJson(reply);
}

void handleWifiScan() {
  if (!requireAuth()) return;
  ui_show_system_status(UI_STATUS_NETWORK, "Scanning Wi-Fi", "Radio scan in progress",
                        -1, 0);
  const int found = WiFi.scanNetworks(false, true, false, 250);
  JsonDocument doc;
  doc["ok"] = found >= 0;
  JsonArray networks = doc["networks"].to<JsonArray>();
  for (int i = 0; i < found; ++i) {
    JsonObject network = networks.add<JsonObject>();
    network["ssid"] = WiFi.SSID(i);
    network["rssi"] = WiFi.RSSI(i);
    network["channel"] = WiFi.channel(i);
    network["secure"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
  }
  WiFi.scanDelete();
  char result[36];
  snprintf(result, sizeof(result), "%d network%s found", found < 0 ? 0 : found,
           found == 1 ? "" : "s");
  ui_show_system_status(found >= 0 ? UI_STATUS_SUCCESS : UI_STATUS_ERROR,
                        found >= 0 ? "Wi-Fi scan complete" : "Wi-Fi scan failed",
                        result, -1, 3500);
  sendJson(doc);
}

void handleWifiSave() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;
  const String ssid = body["ssid"] | "";
  if (!ssid.length() || ssid.length() > 32) {
    sendError(400, "SSID must contain 1 to 32 characters");
    return;
  }
  settings.ssid = ssid;
  if (!body["password"].isNull()) settings.wifiPassword = body["password"].as<String>();
  saveSettings();
  JsonDocument reply;
  reply["ok"] = true;
  reply["message"] = "Wi-Fi saved; restarting";
  sendJson(reply);
  ui_show_system_status(UI_STATUS_RESTART, "Wi-Fi saved", "Restarting speaker", -1,
                        0);
  scheduleReboot(900);
}

void handleSettingsGet() {
  if (!requireAuth()) return;
  JsonDocument doc;
  doc["ok"] = true;
  doc["hostname"] = settings.hostname;
  doc["deviceName"] = settings.deviceName;
  doc["savedSsid"] = settings.ssid;
  doc["apAlways"] = settings.apAlways;
  doc["dlnaEnabled"] = settings.dlnaEnabled;
  doc["dlnaSupported"] = board_can(BOARD_CAP_DLNA);
  doc["apPasswordSet"] = settings.apPassword.length() >= 8;
  doc["defaultAdminPassword"] = settings.adminPassword == "admin";
  doc["githubRepo"] = settings.githubRepo;
  doc["githubAsset"] = settings.githubAsset;
  doc["githubTokenSet"] = settings.githubToken.length() > 0;
  doc["clockSource"] = soft_clock_source_name();
  doc["clockOffsetMinutes"] = soft_clock_utc_offset_min();
  doc["clockNetworkSynced"] = soft_clock_network_synced();
  doc["clock24h"] = soft_clock_use_24h();
  doc["clockAutoSync"] = soft_clock_auto_sync();
  // The zone rule, and what it currently works out to. Both are reported: the
  // rule is what was chosen, the abbreviation and the flag are what it means
  // today, and the daylight-saving question is only answerable by showing them
  // together.
  doc["clockZone"] = soft_clock_zone();
  doc["clockZoneAbbrev"] = soft_clock_zone_abbrev();
  doc["clockDst"] = soft_clock_dst_active();

  JsonObject oled = doc["display"].to<JsonObject>();
  oled["present"] = ui_present();
  oled["blankMode"] = settings.oledBlankMode;
  oled["blankAfterSeconds"] = settings.oledBlankAfterS;
  oled["blankMinSeconds"] = UI_BLANK_AFTER_S_MIN;
  oled["blankMaxSeconds"] = UI_BLANK_AFTER_S_MAX;
  oled["blanked"] = ui_blanked();
  // The live countdowns, so a panel that will not blank can be diagnosed from
  // the page rather than guessed at: whichever number is not climbing is the
  // one being held open, and by what.
  oled["idleSeconds"] = ui_idle_ms() / 1000;
  oled["untouchedSeconds"] = ui_untouched_ms() / 1000;
  // What the analyser is actually hearing, which is what both timers are
  // decided from. Silence reads as the floor; anything playing reads well above
  // it, and a number that will not fall is the answer to "why is it not idle".
  oled["audioPeakDb"] = serialized(String(audio_probe_peak_db(), 1));
  oled["audioHeard"] = audio_probe_last_active() != 0;
  oled["dfBusy"] = df_player_active();

  JsonObject pwr = doc["power"].to<JsonObject>();
  pwr["mode"] = settings.powerMode;
  pwr["threshold"] = settings.powerThreshold;
  pwr["saving"] = power_saving();
  pwr["reason"] = power_reason();
  pwr["blind"] = power_auto_blind();
  pwr["sleepMode"] = settings.sleepMode;
  pwr["sleepAfterSeconds"] = settings.sleepAfterS;
  pwr["sleepMinSeconds"] = POWER_SLEEP_AFTER_S_MIN;
  pwr["sleepMaxSeconds"] = POWER_SLEEP_AFTER_S_MAX;
  pwr["sleepPossible"] = power_sleep_possible();
  pwr["idleSeconds"] = power_idle_ms() / 1000;
  pwr["wokeFromSleep"] = power_woke_from_sleep();
  // The indicator lives on the same card because saving is what overrides it,
  // and the two facts belong next to each other.
  pwr["indicator"] = settings.statusLedMode;
  pwr["indicatorAfterSeconds"] = settings.statusLedAfterS;
  pwr["indicatorMinSeconds"] = STATUS_LED_AFTER_S_MIN;
  pwr["indicatorMaxSeconds"] = STATUS_LED_AFTER_S_MAX;
  pwr["indicatorWired"] = status_led_present();
  // Which layer has it dark right now, so the card can say so rather than
  // leaving the owner to wonder whether the setting took.
  pwr["indicatorMuted"] = status_led_muted();
  pwr["indicatorResting"] = status_led_resting();
  pwr["indicatorState"] = status_led_state_name();

  JsonObject df = doc["dfplayer"].to<JsonObject>();
  df["source"] = settings.dfSource;
  df["volume"] = settings.dfVolume;
  df["volumeMax"] = DF_VOLUME_MAX;
  df["eq"] = settings.dfEq;
  df["loop"] = settings.dfLoop;
  df["loopFolder"] = settings.dfLoopFolder;
  df["autoplay"] = settings.dfAutoplay;

  JsonObject bat = doc["battery"].to<JsonObject>();
  bat["enabled"] = settings.batteryEnabled;
  bat["divider"] = serialized(String(settings.batteryDivider, 3));
  bat["calibration"] = serialized(String(settings.batteryCalibration, 4));
  bat["cells"] = settings.batteryCells;
  bat["full"] = serialized(String(settings.batteryFull, 2));
  bat["empty"] = serialized(String(settings.batteryEmpty, 2));
  bat["low"] = settings.batteryLow;
  bat["critical"] = settings.batteryCritical;
  // Whether there is any hardware behind the form at all, so the page can say
  // "not wired on this board" instead of offering a divider ratio for a pin
  // that does not exist.
  bat["sensePin"] = PIN_BATTERY_SENSE;
  bat["chargePins"] = PIN_BATTERY_CHARGING >= 0 || PIN_BATTERY_FULL >= 0;

  JsonObject led = doc["leds"].to<JsonObject>();
  led["wired"] = LEDS_ENABLED && PIN_LEDS >= 0;
  led["present"] = leds_present();
  led["pin"] = PIN_LEDS;
  led["count"] = LED_COUNT;
  led["enabled"] = settings.leds.enabled;
  led["effect"] = settings.leds.effect;
  led["brightness"] = settings.leds.brightness;
  led["speed"] = settings.leds.speed;
  led["reactivity"] = settings.leds.reactivity;
  led["color"] = colorText(settings.leds.color);
  led["color2"] = colorText(settings.leds.color2);
  led["hearingAudio"] = leds_hearing_audio();
  led["idleOff"] = settings.leds.idleOff;
  led["idleAfterSeconds"] = settings.leds.idleAfterS;
  led["idleMinSeconds"] = LED_IDLE_AFTER_S_MIN;
  led["idleMaxSeconds"] = LED_IDLE_AFTER_S_MAX;
  led["resting"] = leds_resting();
  led["idleSeconds"] = leds_idle_ms() / 1000;
  // Whether there is anything for the reactive effects to react to in this
  // mode at all. DFPlayer audio never passes through this chip, so the music
  // sync has nothing to work with and the page should say so rather than
  // leaving the owner to wonder why the ring is idling.
  led["audioPath"] = !radio_mode_has_dfplayer(radioMode);
  // The effect table comes from the firmware rather than being repeated in the
  // dashboard, so adding an effect stays a one-file change in leds.cpp.
  JsonArray effects = led["effects"].to<JsonArray>();
  for (uint8_t i = 0; i < LED_FX_COUNT; ++i) {
    JsonObject entry = effects.add<JsonObject>();
    entry["name"] = leds_effect_name(i);
    entry["hint"] = leds_effect_hint(i);
  }

  sendJson(doc);
}

void handleSettingsSave() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;
  if (!body["hostname"].isNull()) settings.hostname = cleanHostname(body["hostname"].as<String>());
  if (!body["deviceName"].isNull()) settings.deviceName = cleanDeviceName(body["deviceName"].as<String>(), APP_NAME);
  if (!body["apAlways"].isNull()) settings.apAlways = body["apAlways"].as<bool>();
  if (!body["dlnaEnabled"].isNull()) {
    /*
     * Refused rather than stored-and-ignored on a board without the
     * renderer. A setting that saves and then does nothing is how a
     * dashboard ends up showing a switch that is on next to a service that
     * is not running.
     */
    const bool want = body["dlnaEnabled"].as<bool>();
    if (want && !board_can(BOARD_CAP_DLNA)) {
      sendError(409, board_why_not(BOARD_CAP_DLNA));
      return;
    }
    settings.dlnaEnabled = want;
    dlna_set_enabled(want);
  }
  if (!body["apPassword"].isNull()) {
    const String password = body["apPassword"].as<String>();
    if (password.length() < 8) {
      sendError(400, "Setup AP password must be at least 8 characters");
      return;
    }
    settings.apPassword = password;
  }
  if (!body["adminPassword"].isNull()) {
    const String password = body["adminPassword"].as<String>();
    if (password.length() < 6) {
      sendError(400, "Admin password must be at least 6 characters");
      return;
    }
    settings.adminPassword = password;
    memset(sessions, 0, sizeof(sessions));
  }
  if (!body["githubRepo"].isNull()) settings.githubRepo = body["githubRepo"].as<String>();
  if (!body["githubAsset"].isNull()) settings.githubAsset = body["githubAsset"].as<String>();
  if (!body["githubToken"].isNull()) {
    const String token = body["githubToken"].as<String>();
    if (token.length()) settings.githubToken = token;
  }
  if (body["clearGithubToken"] | false) settings.githubToken = "";

  // DFPlayer start-up defaults. Stored only; they are sent to the module at the
  // next boot, because changing them mid-session would move the volume under
  // somebody who is listening. The live controls on the Media page are the way
  // to change what is playing now.
  if (!body["dfSource"].isNull()) {
    const int want = body["dfSource"].as<int>();
    if (want == DF_SRC_USB || want == DF_SRC_SD || want == DF_SRC_FLASH ||
        want == DF_SRC_AUX) {
      settings.dfSource = (uint8_t)want;
    }
  }
  if (!body["dfVolume"].isNull()) {
    settings.dfVolume =
        (uint8_t)constrain(body["dfVolume"].as<int>(), 0, (int)DF_VOLUME_MAX);
  }
  if (!body["dfEq"].isNull()) {
    settings.dfEq = (uint8_t)constrain(body["dfEq"].as<int>(), 0, 5);
  }
  if (!body["dfLoop"].isNull()) {
    settings.dfLoop = (uint8_t)constrain(body["dfLoop"].as<int>(), 0,
                                        (int)DF_LOOP_RANDOM);
  }
  if (!body["dfLoopFolder"].isNull()) {
    settings.dfLoopFolder =
        (uint8_t)constrain(body["dfLoopFolder"].as<int>(), 1, 99);
  }
  if (!body["dfAutoplay"].isNull()) settings.dfAutoplay = body["dfAutoplay"].as<bool>();

  // Panel blanking, applied immediately rather than at the next boot: the whole
  // card is about what the panel does while you are looking at it.
  bool blankChanged = false;
  if (!body["oledBlankMode"].isNull()) {
    settings.oledBlankMode = (uint8_t)constrain(body["oledBlankMode"].as<int>(),
                                                0, (int)UI_BLANK_ALWAYS);
    blankChanged = true;
  }
  if (!body["oledBlankAfterSeconds"].isNull()) {
    settings.oledBlankAfterS =
        (uint16_t)constrain(body["oledBlankAfterSeconds"].as<int>(),
                            (int)UI_BLANK_AFTER_S_MIN, (int)UI_BLANK_AFTER_S_MAX);
    blankChanged = true;
  }
  if (blankChanged) {
    ui_set_blank((UiBlankMode)settings.oledBlankMode, settings.oledBlankAfterS);
  }

  // Power saving, applied at once for the same reason: the card is about what
  // the speaker is doing while you are looking at it.
  bool powerChanged = false;
  if (!body["powerMode"].isNull()) {
    settings.powerMode =
        (uint8_t)constrain(body["powerMode"].as<int>(), 0, (int)POWER_MODE_AUTO);
    powerChanged = true;
  }
  if (!body["powerThreshold"].isNull()) {
    settings.powerThreshold =
        (uint8_t)constrain(body["powerThreshold"].as<int>(), 0, 100);
    powerChanged = true;
  }
  if (powerChanged) {
    power_configure((PowerMode)settings.powerMode, settings.powerThreshold);
  }

  bool sleepChanged = false;
  if (!body["sleepMode"].isNull()) {
    settings.sleepMode =
        (uint8_t)constrain(body["sleepMode"].as<int>(), 0, (int)SLEEP_MODE_SAVING);
    sleepChanged = true;
  }
  if (!body["sleepAfterSeconds"].isNull()) {
    settings.sleepAfterS = (uint16_t)constrain(
        body["sleepAfterSeconds"].as<int>(), (int)POWER_SLEEP_AFTER_S_MIN,
        (int)POWER_SLEEP_AFTER_S_MAX);
    sleepChanged = true;
  }
  if (sleepChanged) {
    power_configure_sleep((SleepMode)settings.sleepMode, settings.sleepAfterS);
  }

  // The indicator, applied at once like the rest of the card. Saving still
  // wins: status_led_configure() only sets the mode, and the mute sits above it.
  bool indicatorChanged = false;
  if (!body["indicatorMode"].isNull()) {
    settings.statusLedMode = (uint8_t)constrain(
        body["indicatorMode"].as<int>(), 0, (int)STATUS_LED_MODE_COUNT - 1);
    indicatorChanged = true;
  }
  if (!body["indicatorAfterSeconds"].isNull()) {
    settings.statusLedAfterS = (uint16_t)constrain(
        body["indicatorAfterSeconds"].as<int>(), (int)STATUS_LED_AFTER_S_MIN,
        (int)STATUS_LED_AFTER_S_MAX);
    indicatorChanged = true;
  }
  if (indicatorChanged) {
    status_led_configure((StatusLedMode)settings.statusLedMode,
                         settings.statusLedAfterS);
  }

  // The battery pack. Applied immediately rather than at the next boot: these
  // describe the hardware, and a wrong divider showing 8.4 V should be fixable
  // without a restart.
  bool batteryChanged = false;
  if (!body["batteryEnabled"].isNull()) {
    settings.batteryEnabled = body["batteryEnabled"].as<bool>();
    batteryChanged = true;
  }
  if (!body["batteryDivider"].isNull()) {
    settings.batteryDivider = body["batteryDivider"].as<float>();
    batteryChanged = true;
  }
  if (!body["batteryCalibration"].isNull()) {
    settings.batteryCalibration = body["batteryCalibration"].as<float>();
    batteryChanged = true;
  }
  if (!body["batteryCells"].isNull()) {
    settings.batteryCells = (uint8_t)constrain(body["batteryCells"].as<int>(), 1, 4);
    batteryChanged = true;
  }
  if (!body["batteryFull"].isNull()) {
    settings.batteryFull = body["batteryFull"].as<float>();
    batteryChanged = true;
  }
  if (!body["batteryEmpty"].isNull()) {
    settings.batteryEmpty = body["batteryEmpty"].as<float>();
    batteryChanged = true;
  }
  if (!body["batteryLow"].isNull()) {
    settings.batteryLow = (uint8_t)constrain(body["batteryLow"].as<int>(), 1, 90);
    batteryChanged = true;
  }
  if (!body["batteryCritical"].isNull()) {
    settings.batteryCritical =
        (uint8_t)constrain(body["batteryCritical"].as<int>(), 1, 50);
    batteryChanged = true;
  }

  saveSettings();
  if (batteryChanged) {
    applyBatterySettings();
    // The gauge clamps what it cannot use, so read back what it settled on
    // rather than storing a value the dashboard would then show as accepted.
    BatteryStatus b;
    battery_snapshot(&b);
    settings.batteryDivider = b.divider;
    settings.batteryCalibration = b.calibration;
    settings.batteryFull = b.fullVolts;
    settings.batteryEmpty = b.emptyVolts;
    settings.batteryCells = b.cells;
    settings.batteryLow = b.lowPercent;
    settings.batteryCritical = b.criticalPercent;
    saveSettings();
  }
  JsonDocument reply;
  reply["ok"] = true;
  reply["restartRequired"] = true;
  sendJson(reply);
}

/*
 * Settings backup and restore.
 *
 * One JSON file carrying every stored preference, so a board that has been
 * reflashed -- or replaced outright -- can be put back the way it was without
 * walking the whole Settings page again. handleSettingsBackup() writes the file
 * and handleSettingsRestore() reads it back, and the two are kept next to each
 * other on purpose: a key added to one and forgotten in the other is a setting
 * that silently does not survive, which is the one failure a backup feature
 * must not have. scripts/test_settings_backup.py holds them to that.
 *
 * Two stored keys are deliberately not in here, and they are the only two.
 * radioMode decides which of Wi-Fi and Bluetooth owns the antenna, and a file
 * taken in Bluetooth mode would restore a speaker that boots with no dashboard
 * to undo it from -- the same reasoning as the boot sentinel above: a setting
 * the user can change from a web page has to leave a way back. bootFail is that
 * sentinel's own strike count, which describes this boot rather than any
 * preference, and restoring somebody else's is meaningless.
 *
 *
 * The four secrets, and why they are encrypted rather than left out.
 *
 * A backup without the Wi-Fi passphrase, the dashboard password, the setup
 * hotspot password and the GitHub token restores a speaker that cannot reach
 * the network and does not answer to its own password, which is not a restore.
 * Writing them in clear text makes the file as dangerous as the credentials in
 * it. So they travel in an authenticated envelope under a passphrase the owner
 * chooses at download time, and everything else stays readable:
 *
 *   PBKDF2-HMAC-SHA256 over the passphrase, 16-byte salt from the hardware RNG
 *   AES-256-GCM, 12-byte IV, 16-byte tag, over a small JSON of the four values
 *
 * GCM rather than CBC because the tag is what turns a wrong passphrase into a
 * clean refusal instead of four settings quietly restored as line noise. The
 * plaintext is decrypted and verified before any setting is touched, so a bad
 * passphrase changes nothing at all.
 *
 * A blank passphrase does not mean "write them in clear text" -- it means leave
 * them out. The firmware never produces a plaintext secret. It will still read
 * one: a hand-written file, or a v1 backup from before this envelope existed,
 * can carry any of the four next to the ordinary settings and they are applied
 * the same way. That falls out of the format's one rule -- only the keys
 * present are applied -- and it is what lets somebody type a new Wi-Fi password
 * into a backup destined for a different network.
 *
 * The key is derived from the passphrase alone, not from anything on this chip.
 * Binding it to the eFuse MAC would be stronger against a stolen file and would
 * also mean a backup only ever restores to the board it came from, which is
 * half the reason the feature exists.
 */
constexpr uint16_t SETTINGS_BACKUP_VERSION = 2;

// PBKDF2 cost. Well below what a server would use, because this runs on a
// 240 MHz microcontroller inside an HTTP handler: at 50k the derivation is
// order-of-a-second with the SHA accelerator, and the yield below keeps the web
// server, the audio path and the task watchdog alive through it. Restores read
// the count out of the file, so raising this never orphans an old backup.
constexpr uint32_t SETTINGS_BACKUP_ITERATIONS = 50000;
// What a file is allowed to ask for, so a hostile or corrupt one cannot park
// the loop task in a key derivation for ten minutes.
constexpr uint32_t SETTINGS_BACKUP_ITERATIONS_MAX = 400000;
constexpr size_t SETTINGS_BACKUP_SALT_LEN = 16;
constexpr size_t SETTINGS_BACKUP_IV_LEN = 12;
constexpr size_t SETTINGS_BACKUP_TAG_LEN = 16;
// The four secrets as JSON, with room to spare: a 63-character Wi-Fi
// passphrase, two passwords and a GitHub token come to about 350 bytes.
constexpr size_t SETTINGS_BACKUP_SECRETS_MAX = 768;
// The passphrase floor. Short enough not to be a nuisance, long enough that the
// iteration count above is doing useful work rather than decorating a PIN.
constexpr size_t SETTINGS_BACKUP_PASSPHRASE_MIN = 8;

const char *const SETTINGS_SECRET_KEYS[] = {"wifiPassword", "apPassword",
                                            "adminPassword", "githubToken"};

String base64Encode(const uint8_t *data, size_t len) {
  size_t needed = 0;
  mbedtls_base64_encode(nullptr, 0, &needed, data, len);
  char *buf = (char *)malloc(needed + 1);
  if (!buf) return String();
  size_t written = 0;
  String out;
  if (mbedtls_base64_encode((unsigned char *)buf, needed, &written, data, len) == 0) {
    buf[written] = '\0';
    out = buf;
  }
  free(buf);
  return out;
}

// Decoded length, or 0 if the text is not base64 or does not fit.
size_t base64Decode(const String &text, uint8_t *out, size_t outMax) {
  size_t written = 0;
  if (mbedtls_base64_decode(out, outMax, &written,
                            (const unsigned char *)text.c_str(),
                            text.length()) != 0) {
    return 0;
  }
  return written;
}

/*
 * PBKDF2-HMAC-SHA256, one 32-byte block, written out rather than handed to
 * mbedtls_pkcs5_pbkdf2_hmac().
 *
 * The library call is a single blocking loop with no way in, and fifty thousand
 * HMACs inside the loop task is long enough to stall the I2S writer and to put
 * the task watchdog in an interesting mood. Doing the iteration here costs
 * twenty lines and buys a vTaskDelay() every few thousand rounds, which is the
 * difference between a busy second and a glitch in whatever is playing.
 */
bool deriveBackupKey(const String &passphrase, const uint8_t *salt,
                     size_t saltLen, uint32_t iterations, uint8_t out[32]) {
  const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (!info || !iterations) return false;
  mbedtls_md_context_t ctx;
  mbedtls_md_init(&ctx);
  if (mbedtls_md_setup(&ctx, info, 1) != 0) {
    mbedtls_md_free(&ctx);
    return false;
  }
  const unsigned char *key = (const unsigned char *)passphrase.c_str();
  const size_t keyLen = passphrase.length();
  uint8_t block[32], u[32];
  const uint8_t counter[4] = {0, 0, 0, 1};  // one output block, so INT(1)
  bool ok = mbedtls_md_hmac_starts(&ctx, key, keyLen) == 0 &&
            mbedtls_md_hmac_update(&ctx, salt, saltLen) == 0 &&
            mbedtls_md_hmac_update(&ctx, counter, sizeof(counter)) == 0 &&
            mbedtls_md_hmac_finish(&ctx, u) == 0;
  memcpy(block, u, sizeof(block));
  for (uint32_t i = 1; ok && i < iterations; ++i) {
    ok = mbedtls_md_hmac_starts(&ctx, key, keyLen) == 0 &&
         mbedtls_md_hmac_update(&ctx, u, sizeof(u)) == 0 &&
         mbedtls_md_hmac_finish(&ctx, u) == 0;
    for (size_t j = 0; j < sizeof(block); ++j) block[j] ^= u[j];
    if ((i & 0x7FF) == 0) vTaskDelay(1);
  }
  mbedtls_md_free(&ctx);
  if (ok) memcpy(out, block, 32);
  mbedtls_platform_zeroize(block, sizeof(block));
  mbedtls_platform_zeroize(u, sizeof(u));
  return ok;
}

void handleSettingsBackup() {
  if (!requireAuth()) return;

  /*
   * The passphrase arrives in a POST body, not a query string: this endpoint
   * used to be a GET, and a secret in a URL ends up in browser history and in
   * every log between here and there. A missing body is not an error -- it is
   * the unencrypted case, which is to say the one where the secrets are left
   * out -- so this deliberately does not go through readBody().
   */
  String passphrase;
  if ((incomingJsonReady || server.hasArg("plain"))) {
    JsonDocument request;
    if (deserializeJson(request, (incomingJsonReady ? incomingJson : server.arg("plain")))) {
      sendError(400, "Invalid JSON request body");
      return;
    }
    passphrase = request["passphrase"] | "";
  }
  if (passphrase.length() && passphrase.length() < SETTINGS_BACKUP_PASSPHRASE_MIN) {
    sendError(400, String("Backup passphrase must be at least ") +
                       SETTINGS_BACKUP_PASSPHRASE_MIN +
                       " characters, or blank to leave the secrets out");
    return;
  }

  JsonDocument doc;
  doc["app"] = APP_NAME;
  doc["backupVersion"] = SETTINGS_BACKUP_VERSION;
  doc["firmware"] = FW_VERSION;
  doc["device"] = settings.deviceName;
  doc["hostname"] = settings.hostname;
  // Zero if the clock has never been set, which the dashboard shows as an
  // unknown date rather than as 1970.
  doc["createdEpoch"] = (uint32_t)time(nullptr);
  // So the page, and anyone reading the file later, can tell at a glance which
  // of the two kinds of backup this is without decrypting anything.
  doc["encrypted"] = passphrase.length() > 0;
  product_settings(doc["product"].to<JsonObject>());
  JsonDocument catalog;
  if (product_catalog_read(catalog)) doc["catalog"] = catalog.as<JsonVariantConst>();

  JsonObject s = doc["settings"].to<JsonObject>();
  s["hostname"] = settings.hostname;
  s["deviceName"] = settings.deviceName;
  s["ssid"] = settings.ssid;
  s["apAlways"] = settings.apAlways;
  s["dlnaEnabled"] = settings.dlnaEnabled;
  s["githubRepo"] = settings.githubRepo;
  s["githubAsset"] = settings.githubAsset;

  /*
   * The sound settings travel with the backup.
   *
   * They are as much a part of "this speaker, set up the way I like it" as the
   * network is -- a restore that brings back the Wi-Fi and loses the equaliser
   * curve and the alarms is a restore somebody has to finish by hand. The
   * broker password is the one thing left out: it is a credential, and it goes
   * in the encrypted envelope with the other three.
   */
  JsonObject eqJson = s["eq"].to<JsonObject>();
  eqJson["enabled"] = settings.eq.enabled;
  eqJson["preset"] = settings.eq.preset;
  eqJson["preamp"] = settings.eq.preamp;
  eqJson["autoPreamp"] = settings.eq.autoPreamp;
  JsonArray eqGains = eqJson["gain"].to<JsonArray>();
  for (uint8_t i = 0; i < EQ_BANDS; i++) eqGains.add(settings.eq.gain[i]);

  JsonObject voiceJson = s["voice"].to<JsonObject>();
  voiceJson["enabled"] = settings.voice.enabled;
  voiceJson["volume"] = settings.voice.volume;
  voiceJson["duck"] = settings.voice.duck;
  voiceJson["categories"] = settings.voice.categories;
  s["voiceDevices"] = settings.voiceDevices;

  JsonObject mqttJson = s["mqtt"].to<JsonObject>();
  mqttJson["enabled"] = settings.ha.enabled;
  mqttJson["host"] = settings.ha.host;
  mqttJson["port"] = settings.ha.port;
  mqttJson["user"] = settings.ha.user;
  mqttJson["baseTopic"] = settings.ha.baseTopic;
  mqttJson["discoveryPrefix"] = settings.ha.discoveryPrefix;
  mqttJson["discovery"] = settings.ha.discovery;
  mqttJson["publishSeconds"] = settings.ha.publishSeconds;

  JsonArray radioJson = s["radio"].to<JsonArray>();
  for (uint8_t i = 0; i < net_radio_station_count(); i++) {
    RadioStation station;
    if (!net_radio_station(i, &station)) continue;
    JsonObject entry = radioJson.add<JsonObject>();
    entry["name"] = station.name;
    entry["url"] = station.url;
  }

  JsonArray alarmJson = s["alarms"].to<JsonArray>();
  for (uint8_t i = 0; i < alarm_count(); i++) {
    Alarm alarm;
    if (!alarm_get(i, &alarm)) continue;
    JsonObject entry = alarmJson.add<JsonObject>();
    entry["enabled"] = alarm.enabled;
    entry["hour"] = alarm.hour;
    entry["minute"] = alarm.minute;
    entry["days"] = alarm.days;
    entry["source"] = alarm.source;
    entry["target"] = alarm.target;
    entry["volume"] = alarm.volume;
    entry["fadeSeconds"] = alarm.fadeSecs;
    entry["durationSeconds"] = alarm.durationSecs;
    entry["snoozeMinutes"] = alarm.snoozeMins;
    entry["label"] = alarm.label;
  }

  JsonObject df = s["dfplayer"].to<JsonObject>();
  df["source"] = settings.dfSource;
  df["volume"] = settings.dfVolume;
  df["eq"] = settings.dfEq;
  df["loop"] = settings.dfLoop;
  df["loopFolder"] = settings.dfLoopFolder;
  df["autoplay"] = settings.dfAutoplay;

  JsonObject bat = s["battery"].to<JsonObject>();
  bat["enabled"] = settings.batteryEnabled;
  bat["divider"] = serialized(String(settings.batteryDivider, 3));
  bat["calibration"] = serialized(String(settings.batteryCalibration, 4));
  bat["cells"] = settings.batteryCells;
  bat["full"] = serialized(String(settings.batteryFull, 2));
  bat["empty"] = serialized(String(settings.batteryEmpty, 2));
  bat["low"] = settings.batteryLow;
  bat["critical"] = settings.batteryCritical;

  JsonObject oled = s["display"].to<JsonObject>();
  oled["brightnessLevel"] = settings.oledBrightnessLevel;
  oled["blankMode"] = settings.oledBlankMode;
  oled["blankAfterSeconds"] = settings.oledBlankAfterS;

  JsonObject pwr = s["power"].to<JsonObject>();
  pwr["mode"] = settings.powerMode;
  pwr["threshold"] = settings.powerThreshold;
  pwr["sleepMode"] = settings.sleepMode;
  pwr["sleepAfterSeconds"] = settings.sleepAfterS;
  pwr["indicator"] = settings.statusLedMode;
  pwr["indicatorAfterSeconds"] = settings.statusLedAfterS;

  JsonObject led = s["leds"].to<JsonObject>();
  led["enabled"] = settings.leds.enabled;
  led["effect"] = settings.leds.effect;
  led["brightness"] = settings.leds.brightness;
  led["speed"] = settings.leds.speed;
  led["reactivity"] = settings.leds.reactivity;
  led["color"] = colorText(settings.leds.color);
  led["color2"] = colorText(settings.leds.color2);
  led["idleOff"] = settings.leds.idleOff;
  led["idleAfterSeconds"] = settings.leds.idleAfterS;

  // The clock keeps its preferences in its own NVS namespace, so they come
  // through the soft_clock API rather than out of `settings`. The time itself is
  // not backed up -- it would be wrong by however long the file sat around.
  JsonObject clk = s["clock"].to<JsonObject>();
  clk["use24h"] = soft_clock_use_24h();
  clk["autoSync"] = soft_clock_auto_sync();
  clk["offsetMinutes"] = soft_clock_utc_offset_min();
  // The POSIX zone rule, when one is installed. Empty means the speaker is on a
  // plain offset, which restores as exactly that.
  clk["zone"] = soft_clock_zone();

  // The four secrets, as their own document, so what gets encrypted is a
  // self-describing object rather than four values in a fixed order that a
  // later version would have to keep forever.
  JsonDocument secretsDoc;
  JsonObject sec = secretsDoc.to<JsonObject>();
  sec["wifiPassword"] = settings.wifiPassword;
  sec["apPassword"] = settings.apPassword;
  sec["adminPassword"] = settings.adminPassword;
  sec["githubToken"] = settings.githubToken;

  if (passphrase.length()) {
    String plain;
    serializeJson(secretsDoc, plain);
    if (plain.length() > SETTINGS_BACKUP_SECRETS_MAX) {
      sendError(500, "Stored credentials are too long to fit in a backup");
      return;
    }
    uint8_t salt[SETTINGS_BACKUP_SALT_LEN], iv[SETTINGS_BACKUP_IV_LEN];
    uint8_t tag[SETTINGS_BACKUP_TAG_LEN], key[32];
    esp_fill_random(salt, sizeof(salt));
    esp_fill_random(iv, sizeof(iv));
    if (!deriveBackupKey(passphrase, salt, sizeof(salt),
                         SETTINGS_BACKUP_ITERATIONS, key)) {
      sendError(500, "Could not derive a key from that passphrase");
      return;
    }
    uint8_t *cipher = (uint8_t *)malloc(plain.length());
    if (!cipher) {
      mbedtls_platform_zeroize(key, sizeof(key));
      sendError(500, "Out of memory encrypting the backup");
      return;
    }
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
      rc = mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, plain.length(),
                                     iv, sizeof(iv), nullptr, 0,
                                     (const unsigned char *)plain.c_str(),
                                     cipher, sizeof(tag), tag);
    }
    mbedtls_gcm_free(&gcm);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (rc != 0) {
      free(cipher);
      sendError(500, "Could not encrypt the backup");
      return;
    }
    JsonObject env = doc["secrets"].to<JsonObject>();
    env["cipher"] = "AES-256-GCM";
    env["kdf"] = "PBKDF2-HMAC-SHA256";
    env["iterations"] = SETTINGS_BACKUP_ITERATIONS;
    env["salt"] = base64Encode(salt, sizeof(salt));
    env["iv"] = base64Encode(iv, sizeof(iv));
    env["tag"] = base64Encode(tag, sizeof(tag));
    env["data"] = base64Encode(cipher, plain.length());
    free(cipher);
    // The plaintext lived in a String, which reallocates and does not scrub, so
    // this is the best that can be done short of not using one.
    mbedtls_platform_zeroize((void *)plain.c_str(), plain.length());
  }

  /*
   * Pretty-printed, and sent with a filename attached.
   *
   * Indented because a backup nobody can read is a backup nobody trusts: this
   * is the one file here a person may want to open, compare against another
   * speaker, or hand-edit before restoring -- which is most of the argument for
   * encrypting the four secrets rather than the whole document.
   *
   * Content-Disposition is for the curl case. The dashboard fetches this with
   * an Authorization header and names the blob itself, because a plain link
   * would arrive unauthenticated.
   */
  String body;
  serializeJson(doc, body);
  char disposition[128];
  snprintf(disposition, sizeof(disposition),
           "attachment; filename=\"%s-settings.json\"",
           settings.hostname.c_str());
  server.sendHeader("Cache-Control", "no-store");
  server.sendHeader("Content-Disposition", disposition);
  server.send(200, "application/json", body);
  ui_show_system_status(UI_STATUS_SUCCESS, "Settings backed up",
                        passphrase.length() ? "Encrypted, downloaded"
                                            : "No secrets, downloaded",
                        -1, 3000);
}

void handleSettingsRestore() {
  /*
   * What this board could not accept from the file.
   *
   * Declared up here rather than beside each use because the reply at the end
   * reports all of them together, and because a restore that silently drops
   * something is worse than one that refuses: the owner gets the speaker they
   * asked for minus a part they were never told about.
   */
  bool alarmsRetargeted = false;
  bool dlnaDropped = false;
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;

  /*
   * Is this actually one of our backup files?
   *
   * `app` is not compared against APP_NAME: that name can be overridden with a
   * build flag, and refusing a file because the two firmwares were built with
   * different -DAPP_NAME would be a restore that fails for no reason. Its
   * presence, alongside a `settings` object, is enough to tell a backup from
   * whatever other JSON got dropped on the page by accident.
   *
   * The version is the half that matters later: a format change bumps it, and
   * an older firmware then refuses the file outright instead of applying the
   * half of it that still parses. Version 1 predates the encrypted envelope and
   * carried the four secrets in clear text; it still restores, because the
   * plaintext path below never went away.
   */
  JsonObjectConst s = body["settings"].as<JsonObjectConst>();
  if (s.isNull() || body["app"].isNull()) {
    sendError(400, "That file is not a settings backup");
    return;
  }
  const uint16_t version = body["backupVersion"] | (uint16_t)0;
  if (!version || version > SETTINGS_BACKUP_VERSION) {
    sendError(400, String("Backup format version ") + version +
                       " is not supported; this firmware reads up to " +
                       SETTINGS_BACKUP_VERSION);
    return;
  }

  /*
   * The secrets, from whichever of the two places they are in.
   *
   * Plaintext keys sitting next to the ordinary settings are folded in first --
   * that is a v1 file, or one somebody hand-wrote -- and then the encrypted
   * envelope overwrites them, so a file carrying both ends up with the
   * authenticated copy. Everything here happens before the first setting is
   * touched: a wrong passphrase has to leave the speaker exactly as it was.
   */
  JsonDocument secretsDoc;
  JsonObject sec = secretsDoc.to<JsonObject>();
  for (const char *name : SETTINGS_SECRET_KEYS) {
    if (!s[name].isNull()) sec[name] = s[name].as<String>();
  }

  JsonObjectConst env = body["secrets"].as<JsonObjectConst>();
  if (!env.isNull()) {
    const String passphrase = body["passphrase"] | "";
    if (!passphrase.length()) {
      sendError(400, "This backup is encrypted; it needs the passphrase it was "
                     "downloaded with");
      return;
    }
    const String cipherName = env["cipher"] | "";
    const String kdfName = env["kdf"] | "";
    if (cipherName != "AES-256-GCM" || kdfName != "PBKDF2-HMAC-SHA256") {
      sendError(400, "This backup uses an encryption scheme this firmware does "
                     "not know");
      return;
    }
    const uint32_t iterations = env["iterations"] | (uint32_t)0;
    if (!iterations || iterations > SETTINGS_BACKUP_ITERATIONS_MAX) {
      sendError(400, "That backup asks for an unreasonable key derivation cost");
      return;
    }
    uint8_t salt[SETTINGS_BACKUP_SALT_LEN], iv[SETTINGS_BACKUP_IV_LEN];
    uint8_t tag[SETTINGS_BACKUP_TAG_LEN], key[32];
    const String saltText = env["salt"] | "";
    const String ivText = env["iv"] | "";
    const String tagText = env["tag"] | "";
    const String dataText = env["data"] | "";
    if (base64Decode(saltText, salt, sizeof(salt)) != sizeof(salt) ||
        base64Decode(ivText, iv, sizeof(iv)) != sizeof(iv) ||
        base64Decode(tagText, tag, sizeof(tag)) != sizeof(tag)) {
      sendError(400, "That backup's encryption header is malformed");
      return;
    }
    uint8_t *cipher = (uint8_t *)malloc(SETTINGS_BACKUP_SECRETS_MAX);
    if (!cipher) {
      sendError(500, "Out of memory decrypting the backup");
      return;
    }
    const size_t cipherLen =
        base64Decode(dataText, cipher, SETTINGS_BACKUP_SECRETS_MAX);
    if (!cipherLen) {
      free(cipher);
      sendError(400, "That backup's encrypted block is malformed or too long");
      return;
    }
    if (!deriveBackupKey(passphrase, salt, sizeof(salt), iterations, key)) {
      free(cipher);
      sendError(500, "Could not derive a key from that passphrase");
      return;
    }
    // One byte of headroom so the decrypted JSON can be terminated in place.
    uint8_t *plain = (uint8_t *)malloc(cipherLen + 1);
    if (!plain) {
      free(cipher);
      mbedtls_platform_zeroize(key, sizeof(key));
      sendError(500, "Out of memory decrypting the backup");
      return;
    }
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
      rc = mbedtls_gcm_auth_decrypt(&gcm, cipherLen, iv, sizeof(iv), nullptr, 0,
                                    tag, sizeof(tag), cipher, plain);
    }
    mbedtls_gcm_free(&gcm);
    mbedtls_platform_zeroize(key, sizeof(key));
    free(cipher);
    if (rc != 0) {
      mbedtls_platform_zeroize(plain, cipherLen);
      free(plain);
      // MBEDTLS_ERR_GCM_AUTH_FAILED is overwhelmingly a typed-it-wrong, and
      // saying so beats a number. It is also the only answer a tampered file
      // gets, which is the point of the tag.
      LOGF("[web] settings restore: secrets did not authenticate (%d)\n",
                    rc);
      sendError(400, "The passphrase does not match this backup, or the file "
                     "has been altered. Nothing was changed.");
      return;
    }
    plain[cipherLen] = '\0';
    JsonDocument decoded;
    const DeserializationError error = deserializeJson(decoded, (const char *)plain);
    mbedtls_platform_zeroize(plain, cipherLen);
    free(plain);
    if (error) {
      sendError(400, "That backup decrypted to something that is not settings");
      return;
    }
    for (const char *name : SETTINGS_SECRET_KEYS) {
      if (!decoded[name].isNull()) sec[name] = decoded[name].as<String>();
    }
  }

  // Authenticate encrypted credentials before applying any imported state.
  if (!body["product"].isNull() || !body["catalog"].isNull()) {
    String error;
    if (!product_restore(body["product"], body["catalog"], error)) { sendError(400, error); return; }
  }
  /*
   * Applied key by key, and only where the key is present, so a file from an
   * older firmware -- or one somebody trimmed by hand -- restores what it
   * carries and leaves the rest of the speaker alone.
   *
   * The validation mirrors loadSettings() rather than handleSettingsSave().
   * That difference is deliberate: saving is somebody choosing a new value, and
   * a six-character minimum on a new dashboard password belongs there.
   * Restoring is reproducing a state the speaker was already in, and the stock
   * password is "admin" -- five characters. Held to the stricter rule, a backup
   * of a fresh speaker would silently not restore its own password.
   */
  if (!s["hostname"].isNull()) {
    settings.hostname = cleanHostname(s["hostname"].as<String>());
  }
  if (!s["deviceName"].isNull()) {
    settings.deviceName = cleanDeviceName(s["deviceName"].as<String>(), APP_NAME);
  }
  if (!s["ssid"].isNull()) settings.ssid = s["ssid"].as<String>();
  if (!s["apAlways"].isNull()) settings.apAlways = s["apAlways"].as<bool>();
  if (!s["dlnaEnabled"].isNull()) {
    // A backup from a board that has the renderer, restored onto one that
    // does not. Dropped rather than stored, for the same reason the radio
    // stations are, and counted so the reply can say so.
    const bool want = s["dlnaEnabled"].as<bool>();
    settings.dlnaEnabled = want && board_can(BOARD_CAP_DLNA);
    if (want && !settings.dlnaEnabled) dlnaDropped = true;
  }
  if (!s["githubRepo"].isNull()) settings.githubRepo = s["githubRepo"].as<String>();
  if (!s["githubAsset"].isNull()) {
    settings.githubAsset = s["githubAsset"].as<String>();
  }

  if (!sec["wifiPassword"].isNull()) {
    settings.wifiPassword = sec["wifiPassword"].as<String>();
  }
  if (!sec["apPassword"].isNull()) {
    const String password = sec["apPassword"].as<String>();
    if (password.length() >= 8) settings.apPassword = password;
  }
  if (!sec["adminPassword"].isNull()) {
    const String password = sec["adminPassword"].as<String>();
    if (password.length()) settings.adminPassword = password;
  }
  // Unlike the Settings form, an empty token here is not "leave it alone": it
  // means the backup came from a speaker with no token, and clearing it is the
  // correct restore.
  if (!sec["githubToken"].isNull()) {
    settings.githubToken = sec["githubToken"].as<String>();
  }

  JsonObjectConst df = s["dfplayer"].as<JsonObjectConst>();
  if (!df.isNull()) {
    if (!df["source"].isNull()) {
      const int want = df["source"].as<int>();
      if (want == DF_SRC_USB || want == DF_SRC_SD || want == DF_SRC_FLASH ||
          want == DF_SRC_AUX) {
        settings.dfSource = (uint8_t)want;
      }
    }
    if (!df["volume"].isNull()) {
      settings.dfVolume =
          (uint8_t)constrain(df["volume"].as<int>(), 0, (int)DF_VOLUME_MAX);
    }
    if (!df["eq"].isNull()) {
      settings.dfEq = (uint8_t)constrain(df["eq"].as<int>(), 0, 5);
    }
    if (!df["loop"].isNull()) {
      settings.dfLoop =
          (uint8_t)constrain(df["loop"].as<int>(), 0, (int)DF_LOOP_RANDOM);
    }
    if (!df["loopFolder"].isNull()) {
      settings.dfLoopFolder =
          (uint8_t)constrain(df["loopFolder"].as<int>(), 1, 99);
    }
    if (!df["autoplay"].isNull()) settings.dfAutoplay = df["autoplay"].as<bool>();
  }

  JsonObjectConst bat = s["battery"].as<JsonObjectConst>();
  if (!bat.isNull()) {
    if (!bat["enabled"].isNull()) {
      settings.batteryEnabled = bat["enabled"].as<bool>();
    }
    if (!bat["divider"].isNull()) {
      settings.batteryDivider = bat["divider"].as<float>();
    }
    if (!bat["calibration"].isNull()) {
      settings.batteryCalibration = bat["calibration"].as<float>();
    }
    if (!bat["cells"].isNull()) {
      settings.batteryCells = (uint8_t)constrain(bat["cells"].as<int>(), 1, 4);
    }
    if (!bat["full"].isNull()) settings.batteryFull = bat["full"].as<float>();
    if (!bat["empty"].isNull()) settings.batteryEmpty = bat["empty"].as<float>();
    if (!bat["low"].isNull()) {
      settings.batteryLow = (uint8_t)constrain(bat["low"].as<int>(), 1, 90);
    }
    if (!bat["critical"].isNull()) {
      settings.batteryCritical =
          (uint8_t)constrain(bat["critical"].as<int>(), 1, 50);
    }
  }

  JsonObjectConst oled = s["display"].as<JsonObjectConst>();
  if (!oled.isNull()) {
    if (oled["brightnessLevel"].is<int>()) {
      settings.oledBrightnessLevel =
          (uint8_t)constrain(oled["brightnessLevel"].as<int>(), 0, 2);
    }
    if (!oled["blankMode"].isNull()) {
      settings.oledBlankMode = (uint8_t)constrain(oled["blankMode"].as<int>(), 0,
                                                  (int)UI_BLANK_ALWAYS);
    }
    if (!oled["blankAfterSeconds"].isNull()) {
      settings.oledBlankAfterS = (uint16_t)constrain(
          oled["blankAfterSeconds"].as<int>(), (int)UI_BLANK_AFTER_S_MIN,
          (int)UI_BLANK_AFTER_S_MAX);
    }
  }

  JsonObjectConst pwr = s["power"].as<JsonObjectConst>();
  if (!pwr.isNull()) {
    if (!pwr["mode"].isNull()) {
      settings.powerMode =
          (uint8_t)constrain(pwr["mode"].as<int>(), 0, (int)POWER_MODE_AUTO);
    }
    if (!pwr["threshold"].isNull()) {
      settings.powerThreshold =
          (uint8_t)constrain(pwr["threshold"].as<int>(), 0, 100);
    }
    if (!pwr["sleepMode"].isNull()) {
      settings.sleepMode = (uint8_t)constrain(pwr["sleepMode"].as<int>(), 0,
                                              (int)SLEEP_MODE_SAVING);
    }
    if (!pwr["sleepAfterSeconds"].isNull()) {
      settings.sleepAfterS = (uint16_t)constrain(
          pwr["sleepAfterSeconds"].as<int>(), (int)POWER_SLEEP_AFTER_S_MIN,
          (int)POWER_SLEEP_AFTER_S_MAX);
    }
    if (!pwr["indicator"].isNull()) {
      settings.statusLedMode = (uint8_t)constrain(
          pwr["indicator"].as<int>(), 0, (int)STATUS_LED_MODE_COUNT - 1);
    }
    if (!pwr["indicatorAfterSeconds"].isNull()) {
      settings.statusLedAfterS = (uint16_t)constrain(
          pwr["indicatorAfterSeconds"].as<int>(), (int)STATUS_LED_AFTER_S_MIN,
          (int)STATUS_LED_AFTER_S_MAX);
    }
  }

  JsonObjectConst led = s["leds"].as<JsonObjectConst>();
  if (!led.isNull()) {
    if (!led["enabled"].isNull()) settings.leds.enabled = led["enabled"].as<bool>();
    if (!led["effect"].isNull()) {
      const int want = led["effect"].as<int>();
      if (want >= 0 && want < LED_FX_COUNT) settings.leds.effect = (uint8_t)want;
    }
    if (!led["brightness"].isNull()) {
      settings.leds.brightness =
          (uint8_t)constrain(led["brightness"].as<int>(), 0, 255);
    }
    if (!led["speed"].isNull()) {
      settings.leds.speed = (uint8_t)constrain(led["speed"].as<int>(), 0, 255);
    }
    if (!led["reactivity"].isNull()) {
      settings.leds.reactivity =
          (uint8_t)constrain(led["reactivity"].as<int>(), 0, 100);
    }
    // parseColor() keeps the current colour on anything unparseable, which is
    // what the live /api/leds endpoint does with a bad value too.
    settings.leds.color = parseColor(led["color"], settings.leds.color);
    settings.leds.color2 = parseColor(led["color2"], settings.leds.color2);
    if (!led["idleOff"].isNull()) settings.leds.idleOff = led["idleOff"].as<bool>();
    if (!led["idleAfterSeconds"].isNull()) {
      settings.leds.idleAfterS = (uint16_t)constrain(
          led["idleAfterSeconds"].as<int>(), (int)LED_IDLE_AFTER_S_MIN,
          (int)LED_IDLE_AFTER_S_MAX);
    }
  }

  JsonObjectConst clk = s["clock"].as<JsonObjectConst>();
  if (!clk.isNull()) {
    if (!clk["use24h"].isNull()) soft_clock_set_use_24h(clk["use24h"].as<bool>());
    if (!clk["autoSync"].isNull()) {
      soft_clock_set_auto_sync(clk["autoSync"].as<bool>());
    }
    // The zone first: while a rule is installed it outranks a bare offset, and
    // soft_clock_set_utc_offset_min() refuses to override one. Restoring in the
    // other order would silently drop the offset from a backup that has both.
    if (clk["zone"].is<const char *>()) {
      soft_clock_set_zone(clk["zone"].as<const char *>());
    }
    if (clk["offsetMinutes"].is<int32_t>()) {
      soft_clock_set_utc_offset_min(clk["offsetMinutes"].as<int32_t>());
    }
  }
  JsonObjectConst eqIn = s["eq"].as<JsonObjectConst>();
  if (!eqIn.isNull()) {
    if (!eqIn["enabled"].isNull()) settings.eq.enabled = eqIn["enabled"].as<bool>();
    if (!eqIn["preset"].isNull()) {
      settings.eq.preset =
          (uint8_t)constrain(eqIn["preset"].as<int>(), 0, EQ_PRESET_COUNT - 1);
    }
    if (!eqIn["preamp"].isNull()) {
      settings.eq.preamp = (int8_t)constrain(eqIn["preamp"].as<int>(),
                                             EQ_PREAMP_MIN, EQ_PREAMP_MAX);
    }
    if (!eqIn["autoPreamp"].isNull()) {
      settings.eq.autoPreamp = eqIn["autoPreamp"].as<bool>();
    }
    if (eqIn["gain"].is<JsonArrayConst>()) {
      uint8_t i = 0;
      for (JsonVariantConst value : eqIn["gain"].as<JsonArrayConst>()) {
        if (i >= EQ_BANDS) break;
        settings.eq.gain[i++] =
            (int8_t)constrain(value.as<int>(), EQ_GAIN_MIN, EQ_GAIN_MAX);
      }
    }
  }

  JsonObjectConst voiceIn = s["voice"].as<JsonObjectConst>();
  if (!voiceIn.isNull()) {
    if (!voiceIn["enabled"].isNull()) settings.voice.enabled = voiceIn["enabled"].as<bool>();
    if (!voiceIn["volume"].isNull()) {
      settings.voice.volume = (uint8_t)constrain(voiceIn["volume"].as<int>(), 0, 100);
    }
    if (!voiceIn["duck"].isNull()) {
      settings.voice.duck = (uint8_t)constrain(voiceIn["duck"].as<int>(), 0, 100);
    }
    if (!voiceIn["categories"].isNull()) {
      settings.voice.categories =
          (uint8_t)(voiceIn["categories"].as<int>() & VOICE_CAT_ALL);
    }
  }
  if (s["voiceDevices"].is<const char *>()) {
    settings.voiceDevices = s["voiceDevices"].as<String>();
  }

  JsonObjectConst mqttIn = s["mqtt"].as<JsonObjectConst>();
  if (!mqttIn.isNull()) {
    if (!mqttIn["enabled"].isNull()) settings.ha.enabled = mqttIn["enabled"].as<bool>();
    if (mqttIn["host"].is<const char *>()) {
      snprintf(settings.ha.host, sizeof(settings.ha.host), "%s",
               mqttIn["host"].as<const char *>());
    }
    if (!mqttIn["port"].isNull()) {
      settings.ha.port = (uint16_t)constrain(mqttIn["port"].as<int>(), 1, 65535);
    }
    if (mqttIn["user"].is<const char *>()) {
      snprintf(settings.ha.user, sizeof(settings.ha.user), "%s",
               mqttIn["user"].as<const char *>());
    }
    if (mqttIn["baseTopic"].is<const char *>()) {
      snprintf(settings.ha.baseTopic, sizeof(settings.ha.baseTopic), "%s",
               mqttIn["baseTopic"].as<const char *>());
    }
    if (mqttIn["discoveryPrefix"].is<const char *>()) {
      snprintf(settings.ha.discoveryPrefix, sizeof(settings.ha.discoveryPrefix),
               "%s", mqttIn["discoveryPrefix"].as<const char *>());
    }
    if (!mqttIn["discovery"].isNull()) settings.ha.discovery = mqttIn["discovery"].as<bool>();
    if (!mqttIn["publishSeconds"].isNull()) {
      settings.ha.publishSeconds =
          (uint16_t)constrain(mqttIn["publishSeconds"].as<int>(), 5, 600);
    }
  }
  saveAudioSettings();

  /*
   * The station list and the alarms are replaced wholesale rather than merged.
   *
   * Both are lists the owner curated, and a merge would have to answer "is this
   * the same station" from a name and a URL that may both have been edited.
   * Replacing is what a restore means everywhere else in this file, and it is
   * the only behaviour that produces the speaker the backup describes.
   */
  /*
   * A backup taken from a WROVER and restored onto a WROOM.
   *
   * This is the path the capability model exists for. The file is valid, the
   * owner did nothing wrong, and it describes a speaker with twelve radio
   * favourites that this board cannot play. Silently writing them would leave a
   * Radio page full of stations behind a feature that is not in the image;
   * silently dropping them without saying so would look like the restore had
   * failed. So they are dropped, counted, and reported in the reply.
   */
  uint8_t stationsDropped = 0;

  JsonArrayConst radioIn = s["radio"].as<JsonArrayConst>();
  if (!radioIn.isNull()) {
    if (board_can(BOARD_CAP_NET_RADIO) && net_radio_running()) {
      while (net_radio_station_count()) net_radio_remove_station(0);
      for (JsonObjectConst entry : radioIn) {
        net_radio_set_station(RADIO_MAX_STATIONS, entry["name"] | "",
                              entry["url"] | "");
      }
      net_radio_store_stations();
    } else {
      stationsDropped = (uint8_t)radioIn.size();
      LOGF("[restore] %u radio station(s) in the backup were not restored: "
           "%s\n", (unsigned)stationsDropped,
           board_why_not(BOARD_CAP_NET_RADIO));
    }
  }

  JsonArrayConst alarmsIn = s["alarms"].as<JsonArrayConst>();
  if (!alarmsIn.isNull()) {
    while (alarm_count()) alarm_remove(0);
    for (JsonObjectConst entry : alarmsIn) {
      Alarm alarm;
      memset(&alarm, 0, sizeof(alarm));
      alarm.enabled = entry["enabled"] | true;
      alarm.hour = (uint8_t)constrain(entry["hour"] | 7, 0, 23);
      alarm.minute = (uint8_t)constrain(entry["minute"] | 0, 0, 59);
      alarm.days = (uint8_t)((entry["days"] | ALARM_WEEKDAYS) & ALARM_EVERY_DAY);
      alarm.source = (uint8_t)constrain(entry["source"] | 0, 0, ALARM_SRC_COUNT - 1);
      /*
       * A radio alarm on a board with no radio is an alarm that does not go
       * off, and an alarm that does not go off is the worst failure this
       * firmware has -- somebody is asleep behind it. Retargeted to the chime,
       * which works in every profile including Bluetooth, and reported.
       *
       * Retargeted rather than dropped, deliberately: the owner asked to be
       * woken at that time on those days, and that intent survives the change
       * of hardware even though the choice of sound does not.
       */
      if (alarm.source == ALARM_SRC_RADIO && !board_can(BOARD_CAP_NET_RADIO)) {
        alarm.source = ALARM_SRC_CHIME;
        alarm.target = 0;
        alarmsRetargeted = true;
      }
      alarm.target = (uint8_t)constrain(entry["target"] | 0, 0, 99);
      alarm.volume = (uint8_t)constrain(entry["volume"] | 90, 0, 127);
      alarm.fadeSecs = (uint16_t)constrain(entry["fadeSeconds"] | 60, 0, 600);
      alarm.durationSecs = (uint16_t)constrain(entry["durationSeconds"] | 1800, 30, 3600);
      alarm.snoozeMins = (uint8_t)constrain(entry["snoozeMinutes"] | 9, 1, 60);
      snprintf(alarm.label, sizeof(alarm.label), "%s", entry["label"] | "");
      alarm_set(ALARM_MAX, alarm);
    }
  }

  /*
   * Persist, then restart, and do not bother applying anything live.
   *
   * Every other write path here applies what it can immediately, because the
   * card the value came from is about what the speaker is doing while you are
   * looking at it. A restore is the opposite: it changes the hostname, the
   * network and the dashboard password at once, none of which can take effect
   * without a reboot anyway -- and that reboot runs loadSettings(), which is
   * the same clamping and the same leds_configure() / power_configure() /
   * ui_set_blank() calls this would otherwise have to repeat by hand.
   */
  saveSettings();
  JsonDocument reply;
  reply["ok"] = true;
  reply["message"] = "Settings restored; restarting";
  // What could not come across, so the dashboard can say it plainly instead of
  // leaving the owner to notice a missing station list on their own.
  if (stationsDropped) {
    reply["stationsDropped"] = stationsDropped;
    reply["stationsDroppedReason"] = board_why_not(BOARD_CAP_NET_RADIO);
  }
  if (dlnaDropped) {
    reply["dlnaDropped"] = true;
    reply["dlnaDroppedReason"] = board_why_not(BOARD_CAP_DLNA);
  }
  if (alarmsRetargeted) {
    reply["alarmsRetargeted"] = true;
    reply["alarmsRetargetedReason"] =
        "One or more alarms were set to an internet radio station. They now "
        "use the built-in chime, which works on this board.";
  }
  sendJson(reply);
  ui_show_system_status(UI_STATUS_RESTART, "Settings restored",
                        "Restarting speaker", -1, 0);
  scheduleReboot(900);
}

/*
 * The sound page: the five-band equaliser and the spoken announcements.
 *
 * One endpoint for both because they are one card on the dashboard and because
 * both write to the same NVS namespace -- splitting them would mean two flash
 * writes for one Save press.
 */
void handleAudioGet() {
  if (!requireAuth()) return;
  JsonDocument doc;
  doc["ok"] = true;

  EqConfig eq;
  audio_eq_get(&eq);
  JsonObject e = doc["eq"].to<JsonObject>();
  e["enabled"] = eq.enabled;
  e["preset"] = eq.preset;
  e["preamp"] = eq.preamp;
  e["autoPreamp"] = eq.autoPreamp;
  e["active"] = audio_eq_active();
  e["headroomDb"] = serialized(String(audio_eq_headroom_db(), 1));
  e["gainMin"] = EQ_GAIN_MIN;
  e["gainMax"] = EQ_GAIN_MAX;
  e["preampMin"] = EQ_PREAMP_MIN;
  e["preampMax"] = EQ_PREAMP_MAX;
  JsonArray gains = e["gain"].to<JsonArray>();
  JsonArray bands = e["bands"].to<JsonArray>();
  for (uint8_t i = 0; i < EQ_BANDS; i++) {
    gains.add(eq.gain[i]);
    bands.add(EQ_BAND_HZ[i]);
  }
  // The preset list comes from the firmware so that adding a curve in
  // audio_eq.cpp does not need a matching edit in the dashboard.
  JsonArray presets = e["presets"].to<JsonArray>();
  for (uint8_t i = 0; i < EQ_PRESET_COUNT; i++) {
    JsonObject entry = presets.add<JsonObject>();
    entry["name"] = audio_eq_preset_name(i);
    entry["hwEq"] = audio_eq_hw_preset(i);
    JsonArray curve = entry["gain"].to<JsonArray>();
    int8_t values[EQ_BANDS] = {0};
    audio_eq_preset_gains(i, values);
    for (uint8_t b = 0; b < EQ_BANDS; b++) curve.add(values[b]);
  }
  // Which of the two equalisers is actually in the sample path this boot.
  e["inHardware"] = radio_mode_has_dfplayer(radioMode) && df_player_running();

  VoiceConfig voice;
  voice_get(&voice);
  JsonObject v = doc["voice"].to<JsonObject>();
  v["enabled"] = voice.enabled;
  v["volume"] = voice.volume;
  v["duck"] = voice.duck;
  v["categories"] = voice.categories;
  v["busy"] = voice_busy();
  v["devices"] = settings.voiceDevices;
  JsonArray clips = v["clips"].to<JsonArray>();
  for (uint8_t i = 0; i < voice_clip_count(); i++) {
    JsonObject entry = clips.add<JsonObject>();
    entry["id"] = voice_clip_id(i);
    entry["text"] = voice_clip_text(i);
  }
  sendJson(doc);
}

void handleAudioSave() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;

  const String action = body["action"] | "";
  if (action == "say") {
    const uint8_t clip = voice_clip_by_id(body["clip"] | "");
    if (clip >= voice_clip_count()) {
      sendError(400, "No announcement by that name is in this firmware");
      return;
    }
    // A preview is asked for by name and should be heard whatever the category
    // switches say, the same as the console's "say" command.
    VoiceConfig saved;
    voice_get(&saved);
    VoiceConfig loud = saved;
    loud.enabled = true;
    loud.categories = VOICE_CAT_ALL;
    voice_configure(loud);
    voice_say_index(clip, VOICE_CAT_SYSTEM);
    voice_configure(saved);
    JsonDocument reply;
    reply["ok"] = true;
    sendJson(reply);
    return;
  }

  if (body["eq"].is<JsonObjectConst>()) {
    JsonObjectConst e = body["eq"];
    EqConfig eq;
    audio_eq_get(&eq);
    if (!e["enabled"].isNull()) eq.enabled = e["enabled"].as<bool>();
    if (!e["autoPreamp"].isNull()) eq.autoPreamp = e["autoPreamp"].as<bool>();
    if (!e["preamp"].isNull()) eq.preamp = (int8_t)constrain(e["preamp"].as<int>(),
                                                            EQ_PREAMP_MIN, EQ_PREAMP_MAX);
    // A preset and a set of gains can arrive together -- that is what "pick
    // Music, then nudge the bass" looks like -- so the preset is applied first
    // and any explicit gains overwrite it.
    if (!e["preset"].isNull()) {
      const uint8_t preset = (uint8_t)constrain(e["preset"].as<int>(), 0,
                                                EQ_PRESET_COUNT - 1);
      eq.preset = preset;
      audio_eq_preset_gains(preset, eq.gain);
    }
    if (e["gain"].is<JsonArrayConst>()) {
      JsonArrayConst gains = e["gain"];
      uint8_t i = 0;
      bool differs = false;
      for (JsonVariantConst value : gains) {
        if (i >= EQ_BANDS) break;
        const int8_t want = (int8_t)constrain(value.as<int>(), EQ_GAIN_MIN, EQ_GAIN_MAX);
        if (want != eq.gain[i]) differs = true;
        eq.gain[i++] = want;
      }
      // Moving a slider away from the preset's curve is what makes it custom.
      // Sending the preset's own gains back unchanged does not.
      if (differs && e["preset"].isNull()) eq.preset = EQ_PRESET_CUSTOM;
    }
    audio_eq_configure(eq);
    audio_eq_get(&settings.eq);

    // In DFPlayer mode the module has the tone control, so the chosen curve is
    // also pushed to its hardware equaliser. Both are kept in step rather than
    // one shadowing the other.
    if (df_player_running()) {
      const uint8_t hw = audio_eq_hw_preset(settings.eq.preset);
      df_player_set_eq(hw);
      settings.dfEq = hw;
    }
  }

  if (body["voice"].is<JsonObjectConst>()) {
    JsonObjectConst v = body["voice"];
    VoiceConfig voice;
    voice_get(&voice);
    if (!v["enabled"].isNull()) voice.enabled = v["enabled"].as<bool>();
    if (!v["volume"].isNull()) voice.volume = (uint8_t)constrain(v["volume"].as<int>(), 0, 100);
    if (!v["duck"].isNull()) voice.duck = (uint8_t)constrain(v["duck"].as<int>(), 0, 100);
    if (!v["categories"].isNull()) {
      voice.categories = (uint8_t)(v["categories"].as<int>() & VOICE_CAT_ALL);
    }
    voice_configure(voice);
    voice_get(&settings.voice);
    if (v["devices"].is<const char *>()) {
      String map = v["devices"].as<String>();
      if (map.length() > 240) map.remove(240);
      settings.voiceDevices = map;
    }
  }

  saveAudioSettings(true);
  ha_publish_state();
  handleAudioGet();
}

/*
 * Internet radio: the favourites and the transport.
 *
 * The station list is edited one entry at a time and written to flash once, at
 * the end of whatever the request asked for -- so reordering the list from the
 * dashboard is one erase cycle rather than one per move.
 */
/*
 * /api/capabilities -- what this board is, and why an option is not there.
 *
 * The dashboard renders its navigation from this. A WROOM does not draw a Radio
 * page at all, a WROVER does, and neither of them has to know which board it is
 * talking to in order to decide -- which matters because the same dashboard
 * HTML is served by both, and because a page cached from one board must not
 * offer controls on the other.
 *
 * Two rules this endpoint is written to.
 *
 * It never merely omits. Every capability that is off appears with a `reason`
 * in words a person can act on, because "there is no Radio page" and "there is
 * no Radio page because this is a WROOM build" are different amounts of help,
 * and the second one is the difference between a bug report and an
 * understanding. board_why_not() is the single source of those sentences, so
 * the dashboard, the API errors and the serial log all say the same thing.
 *
 * And it is not the enforcement. Everything described here is also checked in
 * the handler that would act on it -- see the capability check at the top of
 * handleRadioPost(). This endpoint exists so the UI does not offer what will be
 * refused; it is not what does the refusing. A client that ignores it entirely
 * cannot get further than one that reads it.
 *
 * Unauthenticated deliberately: it names the hardware and the feature set, not
 * the network, the credentials or anything about what is playing -- and the
 * login page needs to know which product this is before anybody has a session.
 * Nothing here is a secret and nothing here can change anything.
 */
void handleCapabilities() {
  JsonDocument doc;
  doc["ok"] = true;

  // --- identity -----------------------------------------------------------
  const BoardCaps &b = board_caps();
  JsonObject board = doc["board"].to<JsonObject>();
  board["target"] = BOARD_ENV_NAME;
  board["module"] = BOARD_MODULE_NAME;
  board["family"] = "esp32";  // classic ESP32, which is why A2DP exists here
  board["chip"] = b.chip_model;
  // MXX form, as esp_chip_info() reports it: 300 is v3.0. Sent as the raw
  // number and as text so the dashboard does not have to do the division.
  board["revision"] = b.chip_revision;
  char rev[12];
  snprintf(rev, sizeof(rev), "%u.%u", (unsigned)(b.chip_revision / 100),
           (unsigned)(b.chip_revision % 100));
  board["revisionText"] = rev;
  board["firmware"] = FW_VERSION;

  JsonObject flash = board["flash"].to<JsonObject>();
  flash["physicalBytes"] = b.flash_physical_bytes;
  flash["configuredBytes"] = b.flash_configured_bytes;
  flash["ok"] = b.flash_ok;

  /*
   * Physical and mapped external RAM as two numbers, never one.
   *
   * On an N16R8 this reports roughly 8 MB fitted and roughly 4 MB usable, and
   * that gap is the architecture rather than a fault: a classic ESP32 reaches
   * external RAM through a 4 MiB window in the data bus, and the framework
   * reserves part of that window for the banked himem API besides. Reporting
   * only the physical figure is how a feature ends up budgeting memory it
   * cannot address, so both are here and the dashboard shows both.
   */
  JsonObject psram = board["psram"].to<JsonObject>();
  psram["present"] = b.psram_ok;
  psram["physicalBytes"] = b.psram_physical_bytes;
  psram["mappedBytes"] = b.psram_mapped_bytes;
  psram["largestBlock"] =
      b.psram_ok ? heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) : 0;
  psram["expectedByBuild"] = BOARD_EXPECTS_PSRAM ? true : false;
  /*
   * The three himem numbers, so the dashboard can explain "8 MB fitted, 4 MB
   * usable" rather than leaving it looking like a fault. windowBytes is the
   * address space reserved to map the rest, and it comes out of the ordinary
   * heap -- which is why using himem is a trade rather than a free win.
   */
  psram["unmappedBytes"] = b.psram_unmapped_bytes;
  psram["addressableLimit"] = 4u * 1024u * 1024u;
  psram["himemLinked"] = false;
  if (!b.psram_ok) psram["reason"] = board_why_not(BOARD_CAP_PSRAM);

  // The build expected hardware it did not find. Reported at the top level
  // because it outranks every capability underneath it.
  doc["degraded"] = b.degraded;
  if (b.degraded) doc["degradedReason"] = b.degraded_reason;

  // --- capabilities -------------------------------------------------------
  JsonObject caps = doc["capabilities"].to<JsonObject>();
  for (uint8_t i = 0; i < BOARD_CAP_COUNT; i++) {
    const BoardCap cap = (BoardCap)i;
    JsonObject entry = caps[board_cap_name(cap)].to<JsonObject>();
    entry["available"] = board_can(cap);
    if (!board_can(cap)) entry["reason"] = board_why_not(cap);
  }

  // --- the radio profile in force this boot -------------------------------
  /*
   * Profile and source are separate questions and are answered separately. The
   * profile is which radio owns the antenna and cannot change without a reboot;
   * the source is where the audio comes from within it.
   */
  JsonObject profile = doc["profile"].to<JsonObject>();
  profile["id"] = (int)radioMode;
  profile["name"] = management_mode_name(radioMode);
  profile["wifi"] = radio_mode_has_wifi(radioMode);
  profile["bluetooth"] = radio_mode_has_a2dp(radioMode);
  profile["dfplayer"] = radio_mode_has_dfplayer(radioMode);

  /*
   * Which profiles this board will actually switch into, with a reason for each
   * one it will not.
   *
   * The WROOM offers two ways to listen: Wi-Fi with the DFPlayer, and Bluetooth
   * audio. Its Wi-Fi-only profile is still reachable -- it is the recovery
   * profile the boot-strike fallback lands in, and the dashboard has to be able
   * to say so -- but it is marked as carrying no audio rather than presented as
   * a third way to play something, because in that profile nothing plays.
   */
  JsonArray profiles = doc["profiles"].to<JsonArray>();
  for (uint8_t m = 0; m < RADIO_MODE_COUNT; m++) {
    const RadioMode mode = (RadioMode)m;
    JsonObject entry = profiles.add<JsonObject>();
    entry["id"] = (int)mode;
    entry["name"] = management_mode_name(mode);
    entry["current"] = mode == radioMode;

    bool offerable = true;
    const char *why = "";
    if (mode == RADIO_MODE_DFPLAYER && !DFPLAYER_ENABLED) {
      offerable = false;
      why = "The DFPlayer driver was not compiled into this build.";
    } else if (mode == RADIO_MODE_MANAGEMENT &&
               !board_can(BOARD_CAP_NET_RADIO)) {
      entry["audio"] = false;
      entry["note"] = "Dashboard and updates only -- no audio source in this "
                      "profile on this board. Use Wi-Fi + DFPlayer to listen "
                      "to the card or a USB stick.";
    }
    entry["offerable"] = offerable;
    if (!offerable) entry["reason"] = why;
  }

  // --- detected hardware --------------------------------------------------
  /*
   * What this boot actually found, as opposed to what is wired in the pin map.
   *
   * Every optional part of this speaker is absent-tolerant, which has the one
   * cost that a peripheral fitted but not working looks exactly like one that
   * was never fitted. This is where that distinction is made visible.
   */
  JsonObject hw = doc["hardware"].to<JsonObject>();
  hw["oled"] = ui_present();
  hw["rtc"] = soft_clock_rtc_state_name();
  hw["leds"] = LEDS_ENABLED && PIN_LEDS >= 0;
  hw["ledCount"] = LEDS_ENABLED ? LED_COUNT : 0;
  hw["battery"] = battery_present();
  JsonObject df = hw["dfplayer"].to<JsonObject>();
  df["built"] = DFPLAYER_ENABLED ? true : false;
  df["running"] = df_player_running();
  /*
   * The UART pin map, reported per target.
   *
   * This is the one signal that is wired differently on the two boards -- a
   * WROVER-E commits GPIO16/17 to its PSRAM chip, so the DFPlayer's serial link
   * moves to GPIO13/19 there. Reported so the board in your hand can be checked
   * against the board the firmware thinks it is talking to, which is the first
   * thing to look at when a module does not answer.
   */
  df["pinTx"] = PIN_DF_TX;
  df["pinRx"] = PIN_DF_RX;
  df["pinBusy"] = PIN_DF_BUSY;

  // --- supported media ----------------------------------------------------
  /*
   * An exact matrix rather than a claim.
   *
   * Only what has a decoder in this image is listed: arduino-libhelix supplies
   * fixed-point MP3 and AAC and nothing else, so Ogg, Opus, FLAC and WAV are
   * absent -- not "not yet", absent, because no decoder for any of them fits in
   * what is left of the heap in a Wi-Fi profile. Publishing the real list is
   * how a station that will not play stops being a mystery.
   */
  JsonObject media = doc["media"].to<JsonObject>();
  JsonArray codecs = media["codecs"].to<JsonArray>();
#if CAP_NET_RADIO
  {
    JsonObject mp3 = codecs.add<JsonObject>();
    mp3["codec"] = "MP3";
    mp3["container"] = "raw / ICY";
    mp3["sampleRates"] = "32000, 44100, 48000";
    mp3["bitrateMax"] = 320;
    mp3["note"] = "The measured baseline. 128 kbps is what the buffer is sized "
                  "around.";
    JsonObject aac = codecs.add<JsonObject>();
    aac["codec"] = "AAC-LC";
    aac["container"] = "ADTS";
    aac["sampleRates"] = "32000, 44100, 48000";
    aac["bitrateMax"] = 256;
    aac["note"] = "HE-AAC v2 streams announce themselves as AAC and will not "
                  "decode.";
  }
  media["schemes"] = "http, https";
  media["httpsNote"] =
      "One TLS session exists on this chip at a time, and the firmware updater "
      "shares it. An https station waits out a backoff while an update runs.";
#else
  media["schemes"] = "";
  media["reason"] = board_why_not(BOARD_CAP_NET_RADIO);
#endif
  /*
   * The renderer, described as three separate facts, because a controller that
   * cannot find the speaker has three different possible reasons and the
   * dashboard should not make the owner guess which.
   */
  JsonObject dlna = media["dlna"].to<JsonObject>();
  dlna["supported"] = board_can(BOARD_CAP_DLNA);
#if CAP_DLNA
  if (!board_can(BOARD_CAP_DLNA)) {
    dlna["reason"] = board_why_not(BOARD_CAP_DLNA);
  } else {
    DlnaStatus d;
    dlna_snapshot(&d);
    dlna["enabled"] = d.enabled;
    dlna["running"] = d.running;
    dlna["port"] = d.port;
    dlna["name"] = dlna_friendly_name();
    // Renderer only. Saying so here stops a controller author, or an owner
    // reading the API, expecting it to browse or serve anything.
    dlna["role"] = "MediaRenderer";
    dlna["profile"] = "DMR-1.50";
  }
#else
  /*
   * The #if is not belt-and-braces over the runtime check above; it is what
   * keeps the strings out of the image. board_can() is false on this target
   * either way, but a literal inside a branch that never runs is still a
   * literal in flash -- "MediaRenderer" and "DMR-1.50" were both findable in a
   * WROOM binary until this guard existed, which is a small waste and a
   * misleading one to anybody grepping the image for what it can do.
   */
  dlna["reason"] = board_why_not(BOARD_CAP_DLNA);
#endif

  sendJson(doc);
}

/*
 * /api/dlna -- the renderer's switch and what it is doing.
 *
 * Authenticated, unlike the renderer itself. That asymmetry is the point: UPnP
 * has no authentication and cannot be given any, so the control that matters is
 * whether it is running at all, and that control lives behind the dashboard's
 * password.
 */
void handleDlnaGet() {
  if (!requireAuth()) return;
  JsonDocument doc;
  doc["ok"] = true;
  doc["supported"] = board_can(BOARD_CAP_DLNA);
#if !CAP_DLNA
  // The endpoint still exists on a board without the renderer, and answers
  // rather than 404s: the dashboard asks before deciding whether to draw the
  // card, and "not on this board, here is why" is a better answer than a
  // missing route.
  doc["reason"] = board_why_not(BOARD_CAP_DLNA);
  sendJson(doc);
}
#else
  if (!board_can(BOARD_CAP_DLNA)) {
    doc["reason"] = board_why_not(BOARD_CAP_DLNA);
    sendJson(doc);
    return;
  }

  DlnaStatus d;
  dlna_snapshot(&d);
  doc["enabled"] = d.enabled;
  doc["running"] = d.running;
  doc["name"] = dlna_friendly_name();
  doc["port"] = d.port;
  doc["modeHasWifi"] = radio_mode_has_wifi(radioMode);
  const char *state = "stopped";
  switch (d.transport) {
    case DLNA_PLAYING: state = "playing"; break;
    case DLNA_PAUSED: state = "paused"; break;
    case DLNA_TRANSITIONING: state = "opening"; break;
    default: break;
  }
  doc["transport"] = state;
  doc["uri"] = d.uri;
  doc["title"] = d.title;
  doc["controller"] = d.controller;
  doc["volume"] = d.volume;
  doc["muted"] = d.muted;
  doc["subscriptions"] = d.subscriptions;
  doc["actions"] = d.requests;
  /*
   * The formats a controller may send, verbatim from what the decoders can do.
   * The dashboard shows this next to the switch, because "it appeared and then
   * would not play my FLAC" is the question this answers before it is asked.
   */
  doc["formats"] = "MP3 and AAC-LC over http";
  sendJson(doc);
}
#endif

void handleDlnaPost() {
  if (!requireAuth()) return;
  if (!board_can(BOARD_CAP_DLNA)) {
    sendError(409, board_why_not(BOARD_CAP_DLNA));
    return;
  }
  JsonDocument body;
  if (!readBody(body)) return;

  if (!body["enabled"].isNull()) {
    settings.dlnaEnabled = body["enabled"].as<bool>();
    dlna_set_enabled(settings.dlnaEnabled);
    saveSettings();
  }
  if ((body["action"] | "") == "stop") net_radio_stop_cast();
  handleDlnaGet();
}

void handleRadioGet() {
  if (!requireAuth()) return;
  JsonDocument doc;
  doc["ok"] = true;
  /*
   * Three different negatives, kept apart because they need different words on
   * the screen and a different decision from the reader.
   *
   *   supported  this board and this build can do internet radio at all. False
   *              on a WROOM, where the code is not in the image -- so the
   *              dashboard should not render a Radio page rather than render a
   *              broken one.
   *   available  supported, and the driver started this boot. False when the
   *              buffer could not be allocated, which is a memory problem to
   *              go and read the log about.
   *   modeHasWifi the current radio profile has a network at all.
   */
  doc["supported"] = board_can(BOARD_CAP_NET_RADIO);
  if (!board_can(BOARD_CAP_NET_RADIO))
    doc["reason"] = board_why_not(BOARD_CAP_NET_RADIO);
  doc["available"] = net_radio_running();
  doc["modeHasWifi"] = radio_mode_has_wifi(radioMode);
  doc["maxStations"] = RADIO_MAX_STATIONS;
  doc["autostart"] = net_radio_autostart();
  doc["volume"] = net_radio_volume();

  if (net_radio_running()) {
    RadioStatus r;
    net_radio_snapshot(&r);
    JsonObject now = doc["now"].to<JsonObject>();
    now["state"] = net_radio_state_name(r.state);
    now["station"] = r.station;
    now["name"] = r.name;
    now["title"] = r.title;
    now["genre"] = r.genre;
    now["url"] = r.url;
    now["bitrate"] = r.bitrate;
    now["sampleRate"] = r.sampleRate;
    now["channels"] = r.channels;
    now["codec"] = r.codec;
    now["buffer"] = r.bufferPercent;
    now["underruns"] = r.underruns;
    now["reconnects"] = r.reconnects;
    now["bytes"] = r.bytes;
    if (r.error[0]) now["error"] = r.error;
  }

  JsonArray list = doc["stations"].to<JsonArray>();
  for (uint8_t i = 0; i < net_radio_station_count(); i++) {
    RadioStation station;
    if (!net_radio_station(i, &station)) continue;
    JsonObject entry = list.add<JsonObject>();
    entry["name"] = station.name;
    entry["url"] = station.url;
  }
  sendJson(doc);
}

void handleRadioPost() {
  heap_guard_mark("web: /api/radio POST");
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;
  const String action = body["action"] | "";

  /*
   * The capability check comes before everything, including the read of
   * `action`, and it is the one that matters.
   *
   * On a WROOM build net_radio_running() is a stub that returns false, so the
   * check below would already refuse -- but it would refuse with the wrong
   * reason, telling the owner to go and read a serial log about a memory
   * allocation that never happened. This is also the check that a request
   * arriving from somewhere the dashboard does not control has to pass: a
   * restored backup, an imported preset, an MQTT topic, a scheduled alarm.
   * Rendering controls from capabilities is a convenience; refusing here is
   * the enforcement.
   */
  if (!board_can(BOARD_CAP_NET_RADIO)) {
    sendError(409, board_why_not(BOARD_CAP_NET_RADIO));
    return;
  }

  if (!net_radio_running()) {
    sendError(409, radio_mode_has_wifi(radioMode)
                       ? "Internet radio did not start this boot; there was not "
                         "enough memory for its buffer. Check the serial log."
                       : "Internet radio needs Wi-Fi, and Bluetooth mode has "
                         "none -- one antenna, one radio. Switch to Wi-Fi mode "
                         "or Wi-Fi + DFPlayer under Radio mode on the Overview "
                         "page.");
    return;
  }

  bool ok = true;
  bool listChanged = false;

  if (action == "play") {
    ok = net_radio_play_station((uint8_t)(body["index"] | 0));
  } else if (action == "url") {
    const String url = body["url"] | "";
    ok = net_radio_play_url(url.c_str(), body["name"] | (const char *)nullptr);
    if (!ok) {
      sendError(400, "That does not look like a stream address. It has to start "
                     "with http:// or https:// and point at the stream itself, "
                     "not at the station's web page.");
      return;
    }
  } else if (action == "stop") {
    net_radio_stop();
  } else if (action == "toggle") {
    ok = net_radio_toggle();
  } else if (action == "next" || action == "previous") {
    ok = net_radio_step_station(action == "next");
  } else if (action == "volume") {
    net_radio_set_volume((uint8_t)constrain(body["value"] | 0, 0, 127));
  } else if (action == "autostart") {
    net_radio_set_autostart(body["value"] | false);
  } else if (action == "save") {
    const String name = body["name"] | "";
    const String url = body["url"] | "";
    const int index = body["index"] | 255;
    ok = net_radio_set_station((uint8_t)index, name.c_str(), url.c_str());
    if (!ok) {
      sendError(400, net_radio_station_count() >= RADIO_MAX_STATIONS
                         ? "The favourites list is full. Remove one first."
                         : "That does not look like a stream address. It has to "
                           "start with http:// or https://");
      return;
    }
    listChanged = true;
  } else if (action == "delete") {
    ok = net_radio_remove_station((uint8_t)(body["index"] | 255));
    listChanged = ok;
  } else if (action == "move") {
    ok = net_radio_move_station((uint8_t)(body["index"] | 255), body["up"] | true);
    listChanged = ok;
  } else {
    sendError(400, "Unknown radio action");
    return;
  }

  if (!ok) {
    sendError(400, "No station at that position");
    return;
  }
  if (listChanged) {
    net_radio_store_stations();
    // The station list is an entity's option list in Home Assistant, not a
    // value -- so a changed list means the discovery document has to go again.
    ha_announce();
  }
  ha_publish_state();
  handleRadioGet();
}

// ------------------------------------------------------------- alarms ------

void addAlarmJson(JsonObject entry, uint8_t index, const Alarm &alarm) {
  entry["index"] = index;
  entry["enabled"] = alarm.enabled;
  entry["hour"] = alarm.hour;
  entry["minute"] = alarm.minute;
  entry["days"] = alarm.days;
  entry["source"] = alarm.source;
  entry["target"] = alarm.target;
  entry["volume"] = alarm.volume;
  entry["fadeSeconds"] = alarm.fadeSecs;
  entry["durationSeconds"] = alarm.durationSecs;
  entry["snoozeMinutes"] = alarm.snoozeMins;
  entry["skipNext"] = alarm.skipNext;
  entry["label"] = alarm.label;
}

void handleAlarmsGet() {
  if (!requireAuth()) return;
  JsonDocument doc;
  doc["ok"] = true;
  doc["max"] = ALARM_MAX;
  doc["radioAvailable"] = net_radio_running();
  doc["dfAvailable"] = df_player_running();
  doc["sleepStandbyDefault"] = alarm_sleep_standby_default();
  doc["standbyPossible"] = power_sleep_possible();

  AlarmStatus st;
  alarm_status(&st);
  JsonObject now = doc["now"].to<JsonObject>();
  now["state"] = st.state == ALARM_RINGING   ? "ringing"
                 : st.state == ALARM_SNOOZED ? "snoozed"
                                             : "idle";
  now["active"] = st.active;
  now["next"] = st.next;
  now["nextInSeconds"] = st.nextInSecs;
  now["ringingForSeconds"] = st.ringingForSecs;
  now["snoozeLeftSeconds"] = st.snoozeLeftSecs;
  now["rampVolume"] = st.rampVolume;
  now["sleepRunning"] = st.sleepRunning;
  now["sleepLeftSeconds"] = st.sleepLeftSecs;
  now["sleepTotalSeconds"] = st.sleepTotalSecs;

  JsonArray list = doc["alarms"].to<JsonArray>();
  for (uint8_t i = 0; i < alarm_count(); i++) {
    Alarm alarm;
    if (!alarm_get(i, &alarm)) continue;
    addAlarmJson(list.add<JsonObject>(), i, alarm);
  }

  // The station names, so the alarm editor's source dropdown does not have to
  // fetch the radio page as well.
  JsonArray stations = doc["stations"].to<JsonArray>();
  for (uint8_t i = 0; i < net_radio_station_count(); i++) {
    RadioStation station;
    if (net_radio_station(i, &station)) stations.add(station.name);
  }
  sendJson(doc);
}

void handleAlarmsPost() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;
  const String action = body["action"] | "";

  if (action == "save") {
    const int index = body["index"] | 255;
    Alarm alarm;
    // An edit starts from the stored alarm so a partial body changes only what
    // it names; a new one starts from something sensible rather than zeros,
    // because an alarm with a zero duration and no snooze is not an alarm.
    if (!alarm_get((uint8_t)index, &alarm)) {
      memset(&alarm, 0, sizeof(alarm));
      alarm.enabled = true;
      alarm.hour = 7;
      alarm.days = ALARM_WEEKDAYS;
      alarm.volume = 90;
      alarm.fadeSecs = 60;
      alarm.durationSecs = 1800;
      alarm.snoozeMins = 9;
    }
    if (!body["enabled"].isNull()) alarm.enabled = body["enabled"].as<bool>();
    if (!body["hour"].isNull()) alarm.hour = (uint8_t)constrain(body["hour"].as<int>(), 0, 23);
    if (!body["minute"].isNull()) alarm.minute = (uint8_t)constrain(body["minute"].as<int>(), 0, 59);
    if (!body["days"].isNull()) alarm.days = (uint8_t)(body["days"].as<int>() & ALARM_EVERY_DAY);
    if (!body["source"].isNull()) {
      alarm.source = (uint8_t)constrain(body["source"].as<int>(), 0, ALARM_SRC_COUNT - 1);
      /*
       * Refused rather than quietly retargeted, which is the opposite of what
       * a restore does two hundred lines up -- and the difference is who is
       * asking.
       *
       * A restore is a file describing a speaker that no longer exists, and
       * the owner is not watching the field they are about to lose. Here
       * somebody is looking at the form: they picked a source, they are about
       * to be told it is not available on this board, and they can pick
       * another one. Saving something they did not choose would be worse.
       */
      if (alarm.source == ALARM_SRC_RADIO && !board_can(BOARD_CAP_NET_RADIO)) {
        sendError(409, board_why_not(BOARD_CAP_NET_RADIO));
        return;
      }
    }
    if (!body["target"].isNull()) alarm.target = (uint8_t)constrain(body["target"].as<int>(), 0, 99);
    if (!body["volume"].isNull()) alarm.volume = (uint8_t)constrain(body["volume"].as<int>(), 0, 127);
    if (!body["fadeSeconds"].isNull()) {
      alarm.fadeSecs = (uint16_t)constrain(body["fadeSeconds"].as<int>(), 0, 600);
    }
    if (!body["durationSeconds"].isNull()) {
      alarm.durationSecs = (uint16_t)constrain(body["durationSeconds"].as<int>(), 30, 3600);
    }
    if (!body["snoozeMinutes"].isNull()) {
      alarm.snoozeMins = (uint8_t)constrain(body["snoozeMinutes"].as<int>(), 1, 60);
    }
    if (!body["skipNext"].isNull()) alarm.skipNext = body["skipNext"].as<bool>();
    if (body["label"].is<const char *>()) {
      snprintf(alarm.label, sizeof(alarm.label), "%s", body["label"].as<const char *>());
    }
    if (!alarm_set((uint8_t)index, alarm)) {
      sendError(409, String("This speaker holds ") + ALARM_MAX +
                         " alarms. Remove one before adding another.");
      return;
    }
    // An alarm is a switch in Home Assistant, and its name carries the time --
    // so both the value and the entity have changed.
    ha_announce();
  } else if (action == "delete") {
    if (!alarm_remove((uint8_t)(body["index"] | 255))) {
      sendError(400, "No alarm at that position");
      return;
    }
    ha_announce();
  } else if (action == "dismiss") {
    alarm_dismiss();
  } else if (action == "snooze") {
    alarm_snooze();
  } else if (action == "test") {
    if (!alarm_trigger((uint8_t)(body["index"] | 255))) {
      sendError(400, "No alarm at that position");
      return;
    }
  } else if (action == "sleep") {
    const int minutes = constrain(body["minutes"] | 0, 0, 600);
    const bool standby = body["standby"] | alarm_sleep_standby_default();
    alarm_sleep_start((uint16_t)minutes, standby);
  } else if (action == "sleepExtend") {
    alarm_sleep_extend((uint16_t)constrain(body["minutes"] | 15, 1, 600));
  } else if (action == "sleepCancel") {
    alarm_sleep_cancel();
  } else if (action == "sleepStandbyDefault") {
    alarm_set_sleep_standby_default(body["value"] | true);
  } else {
    sendError(400, "Unknown alarm action");
    return;
  }

  ha_publish_state();
  handleAlarmsGet();
}

/*
 * The history behind the graphs.
 *
 * Sent as parallel arrays rather than as an array of objects: 240 samples as
 * objects is about 14 kB of JSON with the key names repeated 240 times, and as
 * columns it is under 4 kB. On a chip assembling this in RAM while a radio
 * stream is running, that difference is the whole design.
 *
 * A null in a column means "no reading", which is not the same as zero and is
 * what a dashboard has to be told in order not to draw a cliff at the point the
 * battery gauge was switched on.
 */
void handleTelemetry() {
  if (!requireAuth()) return;

  const uint16_t count = telemetry_count();

  /*
   * Written straight to the socket, a column at a time.
   *
   * Six arrays of 120 numbers is over seven hundred ArduinoJson slots, and
   * serialising that into a String doubles it again while the String grows --
   * a transient spike of tens of kilobytes on the same heap the firmware
   * updater needs a contiguous 34 kB block from. This is the one endpoint big
   * enough for that to matter, so it is the one endpoint that does not build a
   * document: a fixed scratch buffer, chunked transfer encoding, and a few
   * hundred bytes of peak.
   */
  char buf[96];
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "");

  snprintf(buf, sizeof(buf),
           "{\"ok\":true,\"intervalSeconds\":%u,\"spanSeconds\":%lu,\"count\":%u,",
           (unsigned)TELEMETRY_INTERVAL_S, (unsigned long)telemetry_span_seconds(),
           (unsigned)count);
  server.sendContent(buf);
  snprintf(buf, sizeof(buf),
           "\"uptimeSeconds\":%lu,\"runtimeSeconds\":%lu,\"bootCount\":%lu,",
           (unsigned long)telemetry_uptime_seconds(),
           (unsigned long)telemetry_runtime_seconds(),
           (unsigned long)telemetry_boot_count());
  server.sendContent(buf);

  /*
   * One pass per column rather than one pass building six arrays at once. The
   * ring is read six times, which costs nothing, and in exchange only one
   * column is ever being formatted.
   *
   * A null means "no reading", which is not the same as zero and is what stops
   * the dashboard drawing a cliff at the point the battery gauge was switched
   * on.
   */
  static const char *const COLUMNS[] = {"volts",       "percent", "temperature",
                                        "heap",        "rssi",    "flags"};
  for (uint8_t column = 0; column < 6; column++) {
    snprintf(buf, sizeof(buf), "\"%s\":[", COLUMNS[column]);
    server.sendContent(buf);
    for (uint16_t i = 0; i < count; i++) {
      TelemetrySample sample;
      if (!telemetry_at(i, &sample)) break;
      const char *sep = i ? "," : "";
      switch (column) {
        case 0:
          if (sample.millivolts) {
            snprintf(buf, sizeof(buf), "%s%u.%03u", sep, sample.millivolts / 1000,
                     sample.millivolts % 1000);
          } else {
            snprintf(buf, sizeof(buf), "%snull", sep);
          }
          break;
        case 1:
          if (sample.millivolts) snprintf(buf, sizeof(buf), "%s%u", sep, sample.percent);
          else snprintf(buf, sizeof(buf), "%snull", sep);
          break;
        case 2:
          if (sample.deciCelsius != INT16_MIN) {
            // The sign is carried separately: -0.5 C has an integer part of
            // zero, and "%d.%d" would print it as 0.5.
            const int16_t t = sample.deciCelsius;
            snprintf(buf, sizeof(buf), "%s%s%d.%d", sep, t < 0 ? "-" : "",
                     abs(t / 10), abs(t % 10));
          } else {
            snprintf(buf, sizeof(buf), "%snull", sep);
          }
          break;
        case 3:
          snprintf(buf, sizeof(buf), "%s%u", sep, sample.heapKb);
          break;
        case 4:
          if (sample.rssi) snprintf(buf, sizeof(buf), "%s%d", sep, (int)sample.rssi);
          else snprintf(buf, sizeof(buf), "%snull", sep);
          break;
        default:
          snprintf(buf, sizeof(buf), "%s%u", sep, sample.flags);
          break;
      }
      server.sendContent(buf);
    }
    server.sendContent("],");
  }

  TelemetrySample now;
  telemetry_now(&now);
  server.sendContent("\"now\":{");
  if (now.millivolts) {
    snprintf(buf, sizeof(buf), "\"volts\":%u.%03u,\"percent\":%u,",
             now.millivolts / 1000, now.millivolts % 1000, (unsigned)now.percent);
    server.sendContent(buf);
  }
  if (now.deciCelsius != INT16_MIN) {
    snprintf(buf, sizeof(buf), "\"temperature\":%s%d.%d,",
             now.deciCelsius < 0 ? "-" : "", abs(now.deciCelsius / 10),
             abs(now.deciCelsius % 10));
    server.sendContent(buf);
  }
  if (now.rssi) {
    snprintf(buf, sizeof(buf), "\"rssi\":%d,", (int)now.rssi);
    server.sendContent(buf);
  }
  snprintf(buf, sizeof(buf),
           "\"heap\":%u,\"heapLow\":%u,\"largestBlock\":%u,\"charging\":%s}}",
           (unsigned)now.heapKb, (unsigned)(ESP.getMinFreeHeap() / 1024),
           (unsigned)(ESP.getMaxAllocHeap() / 1024),
           (now.flags & TELEMETRY_CHARGING) ? "true" : "false");
  server.sendContent(buf);
  server.sendContent("");  // ends the chunked response
}

// --------------------------------------------------------------- MQTT ------

void handleMqttGet() {
  if (!requireAuth()) return;
  HaConfig cfg;
  ha_get(&cfg);
  HaStatus st;
  ha_status(&st);

  JsonDocument doc;
  doc["ok"] = true;
  doc["modeHasWifi"] = radio_mode_has_wifi(radioMode);
  doc["enabled"] = cfg.enabled;
  doc["host"] = cfg.host;
  doc["port"] = cfg.port;
  doc["user"] = cfg.user;
  // The broker password is never sent back, for the same reason the Wi-Fi
  // passphrase is not: a dashboard that can be opened can be read.
  doc["passwordSet"] = cfg.password[0] != 0;
  doc["baseTopic"] = cfg.baseTopic;
  doc["discoveryPrefix"] = cfg.discoveryPrefix;
  doc["discovery"] = cfg.discovery;
  doc["publishSeconds"] = cfg.publishSeconds;

  doc["state"] = st.state == HA_OFF           ? "off"
                 : st.state == HA_UNAVAILABLE ? "unavailable"
                 : st.state == HA_CONNECTING  ? "connecting"
                 : st.state == HA_CONNECTED   ? "connected"
                                              : "failed";
  doc["error"] = st.error;
  doc["connects"] = st.connects;
  doc["published"] = st.published;
  doc["received"] = st.received;
  doc["discoveryDone"] = st.discoveryDone;
  if (st.connectedAt) doc["connectedForSeconds"] = (millis() - st.connectedAt) / 1000;
  sendJson(doc);
}

void handleMqttPost() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;

  if ((body["action"] | "") == "announce") {
    ha_announce();
    JsonDocument reply;
    reply["ok"] = true;
    sendJson(reply);
    return;
  }

  HaConfig cfg;
  ha_get(&cfg);
  if (!body["enabled"].isNull()) cfg.enabled = body["enabled"].as<bool>();
  if (body["host"].is<const char *>()) {
    snprintf(cfg.host, sizeof(cfg.host), "%s", body["host"].as<const char *>());
  }
  if (!body["port"].isNull()) cfg.port = (uint16_t)constrain(body["port"].as<int>(), 1, 65535);
  if (body["user"].is<const char *>()) {
    snprintf(cfg.user, sizeof(cfg.user), "%s", body["user"].as<const char *>());
  }
  // An absent password leaves the stored one alone; an empty string clears it.
  if (body["password"].is<const char *>()) {
    snprintf(cfg.password, sizeof(cfg.password), "%s", body["password"].as<const char *>());
  }
  if (body["baseTopic"].is<const char *>()) {
    snprintf(cfg.baseTopic, sizeof(cfg.baseTopic), "%s", body["baseTopic"].as<const char *>());
  }
  if (body["discoveryPrefix"].is<const char *>()) {
    snprintf(cfg.discoveryPrefix, sizeof(cfg.discoveryPrefix), "%s",
             body["discoveryPrefix"].as<const char *>());
  }
  if (!body["discovery"].isNull()) cfg.discovery = body["discovery"].as<bool>();
  if (!body["publishSeconds"].isNull()) {
    cfg.publishSeconds = (uint16_t)constrain(body["publishSeconds"].as<int>(), 5, 600);
  }

  if (cfg.enabled && !cfg.host[0]) {
    sendError(400, "Home Assistant needs the address of your MQTT broker -- the "
                   "machine running Mosquitto, which is usually the one running "
                   "Home Assistant itself.");
    return;
  }

  ha_configure(cfg);
  ha_get(&settings.ha);
  saveAudioSettings();
  handleMqttGet();
}

void handleDisplay() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;
  const String action = body["action"] | "";
  bool handled = false;
  if (action == "next") handled = ui_command("next");
  else if (action == "auto") handled = ui_command("auto");
  else if (action == "screen") {
    char command[20];
    snprintf(command, sizeof(command), "screen %d", constrain(body["value"] | 0, 0, 7));
    handled = ui_command(command);
  } else if (action == "brightness") {
    char command[20];
    snprintf(command, sizeof(command), "bright %d", constrain(body["value"] | 0, 0, 255));
    handled = ui_command(command);
  }
  ui_wake();
  if (!handled) {
    sendError(400, "Unknown or unavailable display action");
    return;
  }
  JsonDocument reply;
  reply["ok"] = true;
  sendJson(reply);
}

void handleClock() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;

  /*
   * Display format and network sync ride on this endpoint and apply on their
   * own, without a time in the body -- so the Clock card behaves like the OLED
   * card next to it: change it, see it, no Save button. A full sync sends them
   * alongside the time and both paths land here.
   */
  if (!body["use24h"].isNull()) soft_clock_set_use_24h(body["use24h"].as<bool>());
  /*
   * The zone rule.
   *
   * Sent as a POSIX TZ string the dashboard picked out of its own list -- there
   * is no zone database on the device, and there is not going to be one. An
   * empty string means "go back to a plain UTC offset", which is what the
   * dashboard's "Fixed offset" entry sends.
   */
  if (body["zone"].is<const char *>()) {
    const char *zone = body["zone"].as<const char *>();
    if (!soft_clock_set_zone(zone)) {
      sendError(400, "That is not a POSIX time zone rule this firmware can "
                     "use. Pick one from the list rather than typing it.");
      return;
    }
  }
  if (!body["autoSync"].isNull()) {
    const bool wanted = body["autoSync"].as<bool>();
    soft_clock_set_auto_sync(wanted);
    // Switching it back on should not wait for the next reconnect to take
    // effect. soft_clock_network_begin() is idempotent and now honours the
    // flag itself, so this is safe either way.
    if (wanted && WiFi.status() == WL_CONNECTED) soft_clock_network_begin();
  }

  const int year = body["year"] | 0;
  const int month = body["month"] | 0;
  const int day = body["day"] | 0;
  const int hour = body["hour"] | -1;
  const int minute = body["minute"] | -1;
  const int second = body["second"] | -1;
  // A preferences-only request carries no date at all, and setting the clock is
  // not what it asked for.
  if (body["year"].isNull()) {
    JsonDocument reply;
    reply["ok"] = true;
    sendJson(reply);
    return;
  }

  if (year < 2024 || year > 2099 || month < 1 || month > 12 || day < 1 ||
      day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
      second < 0 || second > 59) {
    sendError(400, "Invalid browser time");
    return;
  }

  // The browser sends its UTC offset along with the time. Storing it is what
  // keeps the automatic network sync honest: SNTP hands over UTC, and without
  // an offset the speaker would helpfully correct the time the owner just set
  // to something an hour or eight wrong. Sent as minutes east of UTC; the
  // dashboard has already flipped the sign of getTimezoneOffset().
  if (body["offsetMinutes"].is<int32_t>()) {
    soft_clock_set_utc_offset_min(body["offsetMinutes"].as<int32_t>());
  }
  struct tm local = {};
  local.tm_year = year - 1900;
  local.tm_mon = month - 1;
  local.tm_mday = day;
  local.tm_hour = hour;
  local.tm_min = minute;
  local.tm_sec = second;
  local.tm_isdst = -1;
  soft_clock_set(local, CLOCK_SRC_SERIAL);
  ui_show_system_status(UI_STATUS_SUCCESS, "Clock synchronized", "Browser local time",
                        -1, 3000);
  JsonDocument reply;
  reply["ok"] = true;
  sendJson(reply);
}

void handleUpdateAction(bool install) {
  if (!requireAuth()) return;
  if (!startGithubJob(install)) {
    sendError(409, updateSnapshot().message);
    return;
  }
  JsonDocument reply;
  reply["ok"] = true;
  reply["started"] = install ? "install" : "check";
  sendJson(reply, 202);
}

void handleUploadComplete() {
  // Authentication was checked before parsing the body. An admitted upload
  // may finish after its browser session expires.
  const bool ok = browserUploadOk;
  JsonDocument reply;
  reply["ok"] = ok;
  reply[ok ? "message" : "error"] =
      ok ? "Firmware installed; restarting" : browserUploadError;
  sendJson(reply, ok ? 200 : 500);
  browserUploadAccepted = false;
  browserUploadOk = false;
  if (ok) {
    updateSet("success", "Upload installed; restarting", false);
    scheduleReboot(1200);
  }
}

void handleUploadChunk(HTTPRaw &upload) {
  static uint32_t startedAt;
  if (upload.status == RAW_START) {
    startedAt = millis();
    browserUploadAccepted = false;
    browserUploadOk = false;
    browserUploadTotal = (size_t)strtoul(
        server.header("X-Firmware-Size").c_str(), nullptr, 10);
    strlcpy(browserUploadError, "Upload could not be started", sizeof(browserUploadError));
    const UpdateState u = updateSnapshot();
    if (u.busy || githubJobActive.load()) {
      strlcpy(browserUploadError, "Another update is already in progress",
              sizeof(browserUploadError));
      return;
    }
    if (sink && sink->is_connected()) sink->pause();
    if (net_radio_active()) {
      strlcpy(browserUploadError, "Stop radio playback before installing firmware", sizeof(browserUploadError));
      return;
    }
    product_noise_stop();
    updateSet("uploading", "Receiving firmware from browser", true);
    updateProgress(0, browserUploadTotal);
    ota_package_begin();
    browserUploadAccepted = true;
  } else if (upload.status == RAW_WRITE) {
    if (millis() - startedAt > 300000) {
      if (browserUploadAccepted) { ota_package_abort(); updateSet("error", "Upload timed out", false); }
      browserUploadAccepted = false; server.client().stop(); return;
    }
    if (browserUploadAccepted) {
      if (!ota_package_write(upload.buf, upload.currentSize)) {
        strlcpy(browserUploadError, ota_package_error(), sizeof(browserUploadError));
        updateSet("error", ota_package_error(), true);
      } else {
        updateProgress(ota_package_received(), browserUploadTotal);
      }
    }
  } else if (upload.status == RAW_END) {
    if (browserUploadAccepted && ota_package_end()) {
      updateProgress(ota_package_received(), browserUploadTotal);
      updateSet("success", "Upload installed; restarting", false);
      browserUploadOk = true;
    } else {
      if (browserUploadAccepted)
        strlcpy(browserUploadError, ota_package_error(), sizeof(browserUploadError));
      if (browserUploadAccepted) updateSet("error", browserUploadError, false);
    }
  } else if (upload.status == RAW_ABORTED) {
    if (browserUploadAccepted) { ota_package_abort(); updateSet("error", "Upload cancelled", false); }
    strlcpy(browserUploadError, "Upload cancelled", sizeof(browserUploadError));
  }
}

// Wipes settings and Bluetooth bonds. Shared by the dashboard action and the
// BOOT-button hold, so the two can never drift apart. The caller reboots.
void factoryReset() {
  product_reset();
  prefs.clear();

  // Bonds belong to Bluedroid, which is only running in Bluetooth mode. Ask it
  // nicely when it is there...
  if (btActive) {
    const int count = esp_bt_gap_get_bond_device_num();
    if (count > 0) {
      esp_bd_addr_t *list =
          (esp_bd_addr_t *)malloc((size_t)count * sizeof(esp_bd_addr_t));
      if (list) {
        int actual = count;
        if (esp_bt_gap_get_bond_device_list(&actual, list) == ESP_OK) {
          for (int i = 0; i < actual; ++i) esp_bt_gap_remove_bond_device(list[i]);
        }
        free(list);
      }
    }
  }

  // ...and either way wipe the whole NVS partition, which is where Bluedroid
  // keeps them. A reset done from Wi-Fi mode would otherwise leave every
  // pairing behind, and "factory reset" has to mean it whichever mode you are
  // standing in. The caller reboots immediately; the partition reformats itself
  // on the next boot.
  ledsDirty = audioDirty = false;
  prefs.end();
  const esp_err_t err = nvs_flash_erase();
  LOGF("[web] factory reset: settings cleared, nvs erase %s\n",
                esp_err_to_name(err));
}

void handleSystem() {
  if (!requireAuth()) return;
  JsonDocument body;
  if (!readBody(body)) return;
  const String action = body["action"] | "";
  if (action == "reboot") {
    JsonDocument reply;
    reply["ok"] = true;
    reply["message"] = "Restarting";
    sendJson(reply);
    ui_show_system_status(UI_STATUS_RESTART, "Restarting", "Please wait", -1, 0);
    scheduleReboot(700);
  } else if (action == "mode" || action == "startBluetooth") {
    // "startBluetooth" is what older dashboards send; it means the same thing
    // as {"action":"mode","mode":1} and is kept so a cached page still works.
    const int wanted = action == "startBluetooth"
                           ? (int)RADIO_MODE_BLUETOOTH
                           : (body["mode"] | (int)RADIO_MODE_MANAGEMENT);
    if (wanted < 0 || wanted >= (int)RADIO_MODE_COUNT) {
      sendError(400, "Unknown radio mode");
      return;
    }
    const RadioMode target = (RadioMode)wanted;
    if (target == management_radio_mode()) {
      sendError(409, String("Already in ") + management_mode_name(target) +
                         " mode");
      return;
    }
    // Every switch reboots, and the one that leaves Wi-Fi behind takes this
    // dashboard with it. Answer while there is still a connection to answer on,
    // and say which of the two just happened.
    JsonDocument reply;
    reply["ok"] = true;
    reply["mode"] = (int)target;
    reply["message"] =
        radio_mode_has_wifi(target)
            ? String("Switching to ") + management_mode_name(target) +
                  " mode; the speaker restarts and this dashboard comes back "
                  "in a few seconds."
            : String("Switching to ") + management_mode_name(target) +
                  " mode; Wi-Fi and this dashboard go away. Use Change mode "
                  "on the speaker to return.";
    sendJson(reply);
    server.client().flush();
    delay(150);
    management_switch_mode(target);  // does not return
  } else if (action == "standby") {
    if (!power_sleep_possible()) {
      sendError(409, "No wake button is compiled in (PIN_UI_BUTTON is -1), so "
                     "there would be nothing to bring the speaker back.");
      return;
    }
    JsonDocument reply;
    reply["ok"] = true;
    reply["message"] = "Going into standby; press BOOT to wake";
    sendJson(reply);
    // After the reply: power_sleep_now() never returns, and a dashboard left
    // waiting on a socket that never answers reports a failure for something
    // that worked.
    power_sleep_now();
    return;
  } else if (action == "factoryReset") {
    factoryReset();
    JsonDocument reply;
    reply["ok"] = true;
    reply["message"] = "Settings and Bluetooth bonds cleared; restarting";
    sendJson(reply);
    ui_show_system_status(UI_STATUS_RESTART, "Factory reset", "Clearing settings", -1,
                          0);
    scheduleReboot(900);
  } else {
    sendError(400, "Unknown system action");
  }
}

// http://<hostname>.local/ so the dashboard can be reached without hunting for
// the DHCP lease. Started once the station has an address; harmless to call
// again, MDNS.end() makes the restart idempotent.
void startResponder() {
  MDNS.end();
  if (!MDNS.begin(settings.hostname.c_str())) {
    LOGLN("[web] mDNS responder failed to start");
    return;
  }
  MDNS.addService("http", "tcp", 80);
  MDNS.addServiceTxt("http", "tcp", "path", "/");
  MDNS.addServiceTxt("http", "tcp", "version", FW_VERSION);
}

class FirmwareRequestHandler : public RequestHandler {
 public:
  bool canHandle(WebServer &, HTTPMethod method, const String &uri) override {
    return method == HTTP_POST && uri == "/api/update/upload";
  }
  bool canRaw(WebServer &, const String &) override { return true; }
  void raw(WebServer &, const String &, HTTPRaw &data) override { handleUploadChunk(data); }
  bool handle(WebServer &, HTTPMethod, const String &) override { handleUploadComplete(); return true; }
};

class JsonRequestHandler : public RequestHandler {
 public:
  JsonRequestHandler(const char *path, WebServer::THandlerFunction fn) : path_(path), fn_(fn) {}
  bool canHandle(WebServer &, HTTPMethod method, const String &uri) override {
    if (method != HTTP_POST || uri != path_) return false;
    incomingJson = ""; incomingJsonReady = false; rejected_ = false; return true;
  }
  bool canRaw(WebServer &, const String &) override { return true; }
  void raw(WebServer &web, const String &, HTTPRaw &raw) override {
    if (raw.status == RAW_START) {
      incomingJson = ""; incomingJsonReady = true;
      if (!authenticated()) { rejected_ = true; web.send(401, "application/json", "{\"error\":\"Sign in required\"}"); web.client().stop(); return; }
      const int bytes = web.clientContentLength();
      if (path_ == "/api/settings/restore" && net_radio_active()) {
        rejected_ = true; web.send(409, "application/json", "{\"error\":\"Stop radio before restoring settings\"}"); web.client().stop(); return;
      }
      if (bytes < 0 || (size_t)bytes > limit() || !incomingJson.reserve(bytes + 1)) {
        rejected_ = true; web.send(413, "application/json", "{\"error\":\"Request exceeds device limits\"}"); web.client().stop();
      }
    } else if (raw.status == RAW_WRITE && !rejected_) {
      if (incomingJson.length() + raw.currentSize > limit()) { rejected_ = true; web.client().stop(); }
      else incomingJson.concat((const char *)raw.buf, raw.currentSize);
    } else if (raw.status == RAW_ABORTED) { rejected_ = true; incomingJson = ""; }
  }
  bool handle(WebServer &web, HTTPMethod, const String &) override {
    if (!rejected_) {
      if (web.header("Content-Type").startsWith("multipart/")) web.send(415, "application/json", "{\"error\":\"Use JSON\"}");
      else fn_();
    }
    incomingJson = ""; incomingJsonReady = false; return true;
  }
 private:
  size_t limit() const { return path_ == "/api/settings/restore" ? 49152 : 16384; }
  String path_; WebServer::THandlerFunction fn_; bool rejected_ = false;
};
void jsonRoute(const char *path, WebServer::THandlerFunction fn) {
  server.addHandler(new JsonRequestHandler(path, fn));
}

void configureRoutes() {
  const char *requestHeaders[] = {"X-Firmware-Size", "Authorization", "Origin", "Sec-Fetch-Site", "Content-Type"};
  server.collectHeaders(requestHeaders, 5);
  server.on("/", HTTP_GET, [] {
    server.sendHeader("Cache-Control", "no-cache");
    server.sendHeader("Content-Encoding", "gzip");
    server.send_P(200, "text/html; charset=utf-8", (PGM_P)DASHBOARD_GZIP,
                  DASHBOARD_GZIP_LEN);
  });
  server.on("/favicon.svg", HTTP_GET, [] {
    server.sendHeader("Cache-Control", "public, max-age=86400");
    server.send_P(200, "image/svg+xml", DASHBOARD_ICON);
  });
  server.on("/api/auth", HTTP_GET, handleAuth);
  server.on("/api/product", HTTP_GET, [] {
    if (!requireAuth()) return;
    JsonDocument doc; product_settings(doc.to<JsonObject>()); sendJson(doc);
  });
  jsonRoute("/api/product", [] {
    if (!requireAuth()) return;
    JsonDocument doc; if (!readBody(doc)) return;
    String error;
    if (!product_command(doc.as<JsonVariantConst>(), error)) { sendError(400, error); return; }
    JsonDocument reply; reply["ok"] = true; sendJson(reply);
  });
  server.on("/api/catalog", HTTP_GET, [] {
    if (!requireAuth()) return;
    JsonDocument doc; if (!product_catalog_read(doc)) doc.to<JsonArray>(); sendJson(doc);
  });
  server.on("/api/support", HTTP_GET, [] {
    if (!requireAuth()) return;
    JsonDocument doc; product_support(doc.to<JsonObject>());
    server.sendHeader("Content-Disposition", "attachment; filename=speaker-support.json"); sendJson(doc);
  });
  server.on("/api/status", HTTP_GET, handleStatus);
  // Unauthenticated: hardware and feature set only, and the login page needs
  // it before there is a session. See the note on handleCapabilities().
  server.on("/api/capabilities", HTTP_GET, handleCapabilities);
  jsonRoute("/api/media", handleMedia);
  server.on("/api/devices", HTTP_GET, handleDevices);
  jsonRoute("/api/devices", handleDeviceAction);
  server.on("/api/wifi/scan", HTTP_GET, handleWifiScan);
  jsonRoute("/api/wifi", handleWifiSave);
  server.on("/api/settings", HTTP_GET, handleSettingsGet);
  jsonRoute("/api/settings", handleSettingsSave);
  jsonRoute("/api/settings/backup", handleSettingsBackup);
  jsonRoute("/api/settings/restore", handleSettingsRestore);
  jsonRoute("/api/dfplayer", handleDfPlayer);
  server.on("/api/dfplayer/library", HTTP_GET, handleDfLibrary);
  jsonRoute("/api/battery", handleBattery);
  jsonRoute("/api/display", handleDisplay);
  jsonRoute("/api/leds", handleLeds);
  jsonRoute("/api/clock", handleClock);
  server.on("/api/audio", HTTP_GET, handleAudioGet);
  jsonRoute("/api/audio", handleAudioSave);
  server.on("/api/dlna", HTTP_GET, handleDlnaGet);
  jsonRoute("/api/dlna", handleDlnaPost);
  server.on("/api/radio", HTTP_GET, handleRadioGet);
  jsonRoute("/api/radio", handleRadioPost);
  server.on("/api/alarms", HTTP_GET, handleAlarmsGet);
  jsonRoute("/api/alarms", handleAlarmsPost);
  server.on("/api/telemetry", HTTP_GET, handleTelemetry);
  server.on("/api/mqtt", HTTP_GET, handleMqttGet);
  jsonRoute("/api/mqtt", handleMqttPost);
  server.on("/api/update/check", HTTP_POST, [] { handleUpdateAction(false); });
  server.on("/api/update/install", HTTP_POST, [] { handleUpdateAction(true); });
  server.addHandler(new FirmwareRequestHandler());
  jsonRoute("/api/system", handleSystem);
  server.onNotFound([] {
    if (server.uri().startsWith("/api/")) sendError(404, "API endpoint not found");
    else server.sendHeader("Location", "/", true), server.send(302, "text/plain", "");
  });
  server.begin();
}

}  // namespace

// Called by the project-local parser before any request body is allocated.
extern "C" bool speaker_http_body_allowed(const char *uri, const char *type, size_t bytes) {
  if (strncmp(uri, "/api/", 5) || !authenticated()) return false;
  if (!strcmp(uri, "/api/update/upload"))
    return !strcmp(type, "application/octet-stream") && bytes >= 172 && bytes <= ESP.getFreeSketchSpace() + 172;
  const size_t limit = !strcmp(uri, "/api/settings/restore") ? 49152 : 16384;
  return bytes <= limit && (!bytes || String(type).startsWith("application/json"));
}

const char *management_device_name(const char *fallback) {
  if (!stableDeviceName.length()) loadSettings(fallback);
  return stableDeviceName.c_str();
}

RadioMode management_radio_mode() { return radioMode; }

RadioMode management_stored_radio_mode() {
  // loadSettings() is what opens `prefs`, and main.cpp has already been through
  // management_device_name() by the time this is asked -- but say so rather
  // than depend on it, because a getUChar() on a closed Preferences returns the
  // default and that default is a mode.
  if (!stableDeviceName.length()) loadSettings(APP_NAME);
  RadioMode mode = (RadioMode)prefs.getUChar("radioMode", RADIO_MODE_MANAGEMENT);
  if (mode >= RADIO_MODE_COUNT) mode = RADIO_MODE_MANAGEMENT;
  return mode;
}

RadioMode management_next_mode() {
  return (RadioMode)((radioMode + 1) % RADIO_MODE_COUNT);
}

// Short on purpose: these land in a 24-character OLED title ("<name> mode") and
// in one-line serial logs. The dashboard builds its own longer labels from the
// mode id.
const char *management_mode_name(RadioMode mode) {
  switch (mode) {
    case RADIO_MODE_BLUETOOTH: return "Bluetooth";
    case RADIO_MODE_DFPLAYER: return "DFPlayer";
    default: return "Wi-Fi";
  }
}

void management_reboot() {
  ui_show_system_status(UI_STATUS_RESTART, "Restarting", "Please wait", -1, 0);
  scheduleReboot(700);
}

bool management_store_display_brightness(uint8_t level) {
  level = min(level, (uint8_t)2);
  if (prefs.putUChar("uiLevel", level) != sizeof(level)) return false;
  settings.oledBrightnessLevel = level;
  return true;
}

void management_switch_mode(RadioMode mode) {
  // Through a restart rather than by tearing one stack down and building the
  // other up in place. Both stacks own controller state, DMA and tasks, and
  // ESP32-A2DP's end() also forgets the last paired device; a reboot costs a
  // second and guarantees each mode starts from a clean radio.
  if (!stableDeviceName.length()) loadSettings(APP_NAME);
  if (mode >= RADIO_MODE_COUNT) mode = RADIO_MODE_MANAGEMENT;
  prefs.putUChar("radioMode", (uint8_t)mode);
  // Asking for a mode is a fresh start: it gets its full allowance of attempts
  // even if the last thing in that slot fell over.
  prefs.putUChar("bootFail", 0);
  LOGF("[mode] switching to %s mode\n", management_mode_name(mode));
  char title[24];
  snprintf(title, sizeof(title), "%s mode", management_mode_name(mode));
  ui_show_system_status(UI_STATUS_RESTART, title, "Restarting", -1, 0);
  scheduleReboot(700);  // long enough for the panel to land on the message
  while (true) delay(50);
}

bool management_ap_running() { return apRunning; }

void management_factory_reset() {
  factoryReset();
  ui_show_system_status(UI_STATUS_RESTART, "Factory reset",
                        "Settings cleared", -1, 0);
}

void management_set_bt_active(bool active) { btActive = active; }

bool management_update_busy() { return githubJobActive.load() || updateSnapshot().busy; }

bool management_update_request(bool install) { return startGithubJob(install); }

void management_update_status(ManagementUpdateStatus *out) {
  if (!out) return;
  const UpdateState u = updateSnapshot();
  strlcpy(out->phase, u.phase, sizeof(out->phase));
  strlcpy(out->message, u.message, sizeof(out->message));
  strlcpy(out->latestVersion, u.tag, sizeof(out->latestVersion));
  strlcpy(out->releaseUrl, u.releaseUrl, sizeof(out->releaseUrl));
  out->done = u.done;
  out->total = u.total;
  out->available = u.available;
  out->busy = u.busy || githubJobActive.load();
}

bool management_media_action(const char *action, int value) {
  if (!action || !action[0]) return false;
  if (product_noise_control(action, value)) return true;
  const String what(action);
  const int level = product_volume_limit(constrain(value, 0, 127));
  switch (mediaTarget()) {
    case MEDIA_RADIO: return mediaRadio(what, level);
    case MEDIA_DF: return mediaDfPlayer(what, level);
    case MEDIA_BT: return mediaBluetooth(what, level);
    default: return false;
  }
}

/*
 * Which announcement, if any, belongs to this Bluetooth address.
 *
 * The map is stored as text -- "aabbccddeeff:dev_phone,001122334455:bt_ready" --
 * and parsed on each lookup rather than being kept as a table. That sounds
 * wasteful and is not: a lookup happens once per phone that connects, the
 * string is at most a couple of hundred bytes, and the alternative is a parsed
 * copy that has to be kept in step with the setting. Clips are named rather
 * than numbered so that regenerating voice_clips.h with an extra phrase does
 * not silently repoint every mapping at the wrong words.
 *
 * Returns voice_clip_count() when there is no mapping, which is what the caller
 * treats as "say the generic one".
 */
uint8_t management_voice_clip_for(const uint8_t *addr) {
  if (!settings.voiceDevices.length()) return voice_clip_count();

  char wanted[13];
  snprintf(wanted, sizeof(wanted), "%02x%02x%02x%02x%02x%02x", addr[0], addr[1],
           addr[2], addr[3], addr[4], addr[5]);

  int from = 0;
  while (from < (int)settings.voiceDevices.length()) {
    int comma = settings.voiceDevices.indexOf(',', from);
    if (comma < 0) comma = settings.voiceDevices.length();
    const int colon = settings.voiceDevices.indexOf(':', from);
    if (colon > from && colon < comma) {
      String mac = settings.voiceDevices.substring(from, colon);
      mac.trim();
      mac.toLowerCase();
      mac.replace(":", "");
      mac.replace("-", "");
      if (mac == wanted) {
        String clip = settings.voiceDevices.substring(colon + 1, comma);
        clip.trim();
        return voice_clip_by_id(clip.c_str());
      }
    }
    from = comma + 1;
  }
  return voice_clip_count();
}

void management_store_audio() {
  audio_eq_get(&settings.eq);
  if (df_player_running()) {
    const uint8_t hw = audio_eq_hw_preset(settings.eq.enabled ? settings.eq.preset : EQ_PRESET_FLAT);
    df_player_set_eq(hw);
    if (hw != settings.dfEq) {
      settings.dfEq = hw;
    }
  }
  voice_get(&settings.voice);
  ha_get(&settings.ha);
  saveAudioSettings(true);
}

void management_store_leds() {
  // Both console commands and MQTT use this path. MQTT can send a command for
  // every slider step, so use the same quiet interval as the web controls.
  leds_get(&settings.leds);
  ledsDirty = true;
  ledsDirtyAt = millis();
}

void management_flush_settings() { flushSettingsPersistence(); }

void management_df_defaults(uint8_t *source, uint8_t *volume, uint8_t *eq,
                           uint8_t *loop, uint8_t *loopFolder, bool *autoplay) {
  if (!stableDeviceName.length()) loadSettings(APP_NAME);
  if (source) *source = settings.dfSource;
  if (volume) *volume = min(settings.dfVolume, (uint8_t)((uint16_t)product_start_volume() * DF_VOLUME_MAX / 127));
  if (eq) *eq = settings.dfEq;
  if (loop) *loop = settings.dfLoop;
  if (loopFolder) *loopFolder = settings.dfLoopFolder;
  if (autoplay) *autoplay = settings.dfAutoplay;
}

bool management_led_state(StatusLedState *out) {
  /*
   * The battery outranks everything, including Bluetooth mode where the rest of
   * this function declines to say anything. A cell about to cut out is the one
   * fact that matters more than what is playing -- and unlike the network
   * states below, it is true in every mode, so the early return for Bluetooth
   * mode comes after this rather than before it.
   *
   * `battery_critical()` is already "critical and not charging", so a speaker on
   * a charger stops flashing about it and goes back to showing the audio state.
   */
  if (battery_critical()) {
    *out = LED_BATTERY_LOW;
    return true;
  }

  if (radioMode == RADIO_MODE_BLUETOOTH) return false;

  const UpdateState u = updateSnapshot();
  if (u.busy) {
    *out = LED_UPDATING;
    return true;
  }
  // Failures are worth shouting about, but not forever.
  if (strcmp(u.phase, "error") == 0 && millis() - updatePhaseAt < 20000) {
    *out = LED_FAULT;
    return true;
  }
  // Radio and UPnP share the same decoder. Show its state before falling back
  // to the DFPlayer or network readiness; never infer playback from Bluetooth
  // startup in a profile that deliberately releases Bluetooth.
  if (net_radio_running() &&
      !(radioMode == RADIO_MODE_DFPLAYER && df_player_active() && !net_radio_owns_dac())) {
    RadioStatus r;
    net_radio_snapshot(&r);
    switch (r.state) {
      case RADIO_CONNECTING: *out = LED_STREAM_CONNECTING; return true;
      case RADIO_BUFFERING: *out = LED_BUFFERING; return true;
      case RADIO_RECONNECTING: *out = LED_RECONNECTING; return true;
      case RADIO_PLAYING:
        *out = time_shift_paused() ? LED_PAUSED : LED_BT_STREAMING;
        return true;
      case RADIO_ERROR: *out = LED_STREAM_ERROR; return true;
      default: break;
    }
  }
  // In DFPlayer mode the speaker plays audio *and* runs Wi-Fi, so the network
  // only gets the LED while it is still finding its feet. Once the station is
  // home, what the speaker is doing is playing: decline here and let main.cpp
  // show the module's state instead.
  if (radioMode == RADIO_MODE_DFPLAYER) {
    if (apRunning && WiFi.status() != WL_CONNECTED) {
      *out = LED_SETUP_AP;
      return true;
    }
    if (WiFi.status() == WL_CONNECTED) return false;
    *out = LED_WIFI_CONNECTING;
    return true;
  }
  // With no active stream, show network readiness rather than Bluetooth boot.
  if (apRunning && WiFi.status() != WL_CONNECTED) {
    *out = LED_SETUP_AP;
    return true;
  }
  *out = WiFi.status() == WL_CONNECTED ? LED_IDLE : LED_WIFI_CONNECTING;
  return true;
}

/// Same format as main.cpp's, for the same reason: Wi-Fi plus the dashboard are
/// the largest single thing spending from the heap every other stage is drawing
/// on, and one figure at the end cannot say what went where.
static void heapMark(const char *stage) {
  LOGF("[heap] %-18s %6u free, %6u largest\n", stage,
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
}

void management_begin(BluetoothA2DPSink &a2dp) {
  sink = &a2dp;
  if (!stableDeviceName.length()) loadSettings(APP_NAME);
  radioMode = (RadioMode)prefs.getUChar("radioMode", RADIO_MODE_MANAGEMENT);
  if (radioMode >= RADIO_MODE_COUNT) radioMode = RADIO_MODE_MANAGEMENT;

  // See the boot sentinel note above. Wi-Fi mode is the fallback, so it never
  // takes a strike -- it just clears whatever the last mode left behind.
  bootStrikes = prefs.getUChar("bootFail", 0);
  if (radioMode == RADIO_MODE_MANAGEMENT) {
    if (bootStrikes) prefs.putUChar("bootFail", 0);
  } else if (radioMode != RADIO_MODE_BLUETOOTH && bootStrikes >= BOOT_STRIKES_MAX) {
    LOGF("[mode] %s mode failed to stay up %u times in a row. Falling "
                  "back to Wi-Fi mode so the dashboard is reachable; pick a "
                  "mode again from there once you know why.\n",
                  management_mode_name(radioMode), (unsigned)bootStrikes);
    ui_show_system_status(UI_STATUS_ERROR, "Mode failed", "Back to Wi-Fi", -1,
                          10000);
    radioMode = RADIO_MODE_MANAGEMENT;
    prefs.putUChar("radioMode", (uint8_t)radioMode);
    prefs.putUChar("bootFail", 0);
  } else {
    if (bootStrikes >= BOOT_STRIKES_MAX) {
      LOGLN("[mode] repeated Bluetooth boot failures; keeping Wi-Fi off. "
            "Use BOOT to switch modes; check the reset reason above.");
    }
    prefs.putUChar("bootFail", (uint8_t)(bootStrikes < BOOT_STRIKES_MAX
                                          ? bootStrikes + 1 : BOOT_STRIKES_MAX));
    bootStrikePending = true;
  }

  /*
   * The battery gauge, before any mode-specific bring-up.
   *
   * It is the one block here that belongs to every mode: it powers the speaker
   * whatever the radio is doing, and Bluetooth mode returns from this function
   * a few lines below without ever reaching the Wi-Fi code. Configured from NVS
   * and started in one go, because the stored divider and trim are what make the
   * first reading meaningful rather than a number to be corrected later.
   */
  applyBatterySettings();
  battery_begin();

  /*
   * The equaliser and the announcements, also before the mode branch.
   *
   * Both are in the sample path in Bluetooth mode, which has no dashboard to
   * configure them from -- so a curve dialled in over Wi-Fi has to be picked up
   * here or it would only apply in the mode it was set in. The Home Assistant
   * settings are copied at the same time so saving audio settings offline keeps
   * the broker configuration. The MQTT client itself is created lazily on the
   * first connection attempt, which only Wi-Fi modes reach.
   */
  applyAudioSettings();

  /*
   * Hand the stored renderer setting to dlna.cpp, in the Wi-Fi profiles only.
   *
   * Not in Bluetooth mode, and not conditionally-with-a-comment: in that
   * profile there is no network at all, and telling the renderer it is enabled
   * would leave dlna_loop() polling WiFi.status() forever for a station that is
   * never going to exist. The setting is remembered and applies again the next
   * time a Wi-Fi profile boots.
   */
  if (radio_mode_has_wifi(radioMode) && board_can(BOARD_CAP_DLNA))
    dlna_set_enabled(settings.dlnaEnabled);

  if (radioMode == RADIO_MODE_BLUETOOTH) {
    // Not one Wi-Fi call. Leaving the driver uninitialised is the point: the
    // antenna, the coexistence scheduler and ~50 KB of heap all stay with the
    // Bluetooth stack. main.cpp starts the sink.
    LOGLN("[mode] Bluetooth mode: Wi-Fi is off. Hold BOOT for the menu.");
    return;
  }

  if (radioMode == RADIO_MODE_DFPLAYER) {
    /*
     * Wi-Fi gets the radio to itself, exactly as in Wi-Fi only mode, and for a
     * better reason: there is no second radio in this mode to share it with.
     * The audio source is a serial peripheral, so the setup access point is
     * allowed, the dashboard behaves identically, and the whole Bluetooth
     * controller -- both halves -- is released below, which is the largest heap
     * saving any mode makes.
     *
     * main.cpp starts the module; see service_dfplayer() there. It is not
     * started here because the driver wants to log after the serial console is
     * up and because a card that takes a second to mount should not hold up the
     * network bring-up.
     */
    LOGLN("[mode] DFPlayer mode: audio comes from the DFPlayer Mini "
                   "over serial. Both Bluetooth radios are off.");
  } else {
    LOGLN("[mode] Wi-Fi mode: Bluetooth is off. Hold BOOT for the menu.");
  }

  /*
   * Give the Bluetooth stack's RAM back before anything asks for it.
   *
   * The controller and Bluedroid own several fixed regions of DRAM that the
   * linker reserves whether or not they are ever initialised. In Wi-Fi mode
   * they never are -- and holding on to them left about 49 KB of heap free,
   * which is not enough for a TLS handshake against the root bundle. That is
   * what "GitHub check failed: connection refused (-1)" was: not a refused
   * connection, a handshake that could not be allocated.
   *
   * Releasing is one way. The memory does not come back until a reset, which is
   * exactly how mode switching works here anyway -- management_switch_mode()
   * persists the choice and reboots -- so there is nothing to lose. Every
   * esp_bt_* call in this file is behind btActive, which stays false all the
   * way through this mode.
   */
  {
    const uint32_t heapBefore = ESP.getFreeHeap();
    const esp_err_t released = esp_bt_mem_release(ESP_BT_MODE_BTDM);
    LOGF("[mode] bluetooth memory released: %s (heap %u -> %u)\n",
                  esp_err_to_name(released), (unsigned)heapBefore,
                  (unsigned)ESP.getFreeHeap());
  }

  WiFi.persistent(false);
  WiFi.setHostname(settings.hostname.c_str());
  WiFi.onEvent(onWifiEvent);

  // Leave Wi-Fi power save at its default. Nothing shares the antenna in this
  // mode, but modem sleep costs nothing a dashboard would notice.

  if (settings.ssid.length()) {
    // Station first and on its own, even when the AP is meant to stay up. The
    // initial connect sweeps the band, and an AP raised before that finishes is
    // dragged off channel with it -- clients see the SSID and then fail to
    // associate. management_loop() raises the AP once the station has settled
    // on a channel, or given up.
    WiFi.mode(WIFI_STA);
    // Adopt the router's regulatory domain from its beacons. Without 802.11d
    // the station is stuck on the "01" world-safe channels and a router sitting
    // on channel 12 or 13 shows up in a scan but can never be associated with.
    esp_wifi_set_country_code("01", true);
    WiFi.begin(settings.ssid.c_str(), settings.wifiPassword.c_str());
    wifiStartedAt = millis();
    ui_show_system_status(UI_STATUS_NETWORK, "Connecting Wi-Fi",
                          settings.ssid.c_str(), -1, 0);
    LOGF("[web] connecting Wi-Fi: %s\n", settings.ssid.c_str());
    heapMark("wifi station");
  } else {
    startAccessPoint();
    heapMark("wifi ap");
  }
  configureRoutes();
  heapMark("dashboard routes");

  // MQTT last, and only in the modes that have a network. It connects from
  // management_loop() once the station is up rather than blocking here on a
  // broker that may not exist.
  ha_begin();
  LOGLN("[web] dashboard login: admin (change the default password)");
}

void management_loop() {
  // Before the mode check: every mode has to be able to clear its own strike,
  // including the ones that return immediately below.
  if (bootStrikePending && millis() > BOOT_STABLE_MS) {
    bootStrikePending = false;
    prefs.putUChar("bootFail", 0);
    LOGF("[mode] %s mode is stable\n", management_mode_name(radioMode));
  }

  // Before the mode check for the same reason the strike above is: the console
  // can change the lighting in a mode that has no dashboard at all.
  serviceSettingsPersistence();

  if (!radio_mode_has_wifi(radioMode)) return;
  servicePendingGithubJob();

  // Marked so a stall in loop() can be told apart from one in the renderer.
  // NetworkClient::write() retries a peer that is not reading ten times with a
  // one-second select() each, so one browser tab that has gone to sleep can
  // hold this call for the best part of ten seconds, and the heap guard's
  // "loop() has not run" line is otherwise the only evidence.
  heap_guard_mark("web: serving a dashboard request");
  server.handleClient();
  heap_guard_mark("web: dashboard idle");
  // After the web server, so a request is never held up behind a broker that
  // has stopped answering. ha_loop() returns immediately when MQTT is off or
  // the station is down, which is most passes.
  ha_loop();
  if (WiFi.status() == WL_CONNECTED && !announcedIp) {
    announcedIp = true;
    // parkStation() switched the core's own retry off to keep the access point
    // on one channel. The station is home now, so hand normal reconnection back.
    WiFi.setAutoReconnect(true);
    staRetryStartedAt = 0;
    if (!settings.apAlways && !apClients) stopAccessPoint("station connected");
    const String ip = WiFi.localIP().toString();
    startResponder();
    heapMark("dhcp + mdns");
    stationUpAt = millis() | 1;  // never 0: that is the "not yet" sentinel
    // There is internet now, so there is no reason for the clock to be a guess.
    // SNTP keeps re-syncing on its own from here; soft_clock_tick() adopts each
    // answer. This is also what makes the updater's TLS work on a board that
    // has been unplugged for a month -- certificate validity is checked against
    // this clock, and a chain that has not started yet fails the handshake.
    soft_clock_network_begin();
    status_led_blip(2);
    ui_show_system_status(UI_STATUS_NETWORK, "Dashboard ready", ip.c_str(), -1,
                          6000);
    voice_say(VOICE_WIFI_CONNECTED, VOICE_CAT_CONNECTION);
    LOGF("[web] dashboard: http://%s/ or http://%s.local/\n",
                  ip.c_str(), settings.hostname.c_str());
  } else if (WiFi.status() != WL_CONNECTED && announcedIp) {
    announcedIp = false;
    soft_clock_network_end();
    // Restart the grace period. Without this the stale boot timestamp makes any
    // momentary drop raise the access point on the very next loop, which parks
    // the station and stops it reconnecting on its own.
    wifiStartedAt = millis();
    ui_show_system_status(UI_STATUS_NETWORK, "Wi-Fi disconnected",
                          "Reconnecting", -1, 4000);
  }
  // Raise the setup AP once the station has settled -- associated, if the AP is

  // configured to stay up alongside it, or clearly failed. Never mid-scan.
  if (settings.ssid.length() && !apRunning &&
      ((settings.apAlways && WiFi.status() == WL_CONNECTED) ||
       (WiFi.status() != WL_CONNECTED &&
        millis() - wifiStartedAt > FIRST_CONNECT_GRACE_MS))) {
    startAccessPoint();
  }
  if (apRunning && !settings.apAlways && !apClients && millis() - apOpenedAt > 600000) {
    apExpired = true; stopAccessPoint("setup window expired");
    if (settings.ssid.length()) WiFi.begin(settings.ssid.c_str(), settings.wifiPassword.c_str());
  }
  serviceStationRetry();
  serviceStartupUpdateCheck();
}

#endif
