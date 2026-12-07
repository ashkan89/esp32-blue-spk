#include "button_menu.h"

#include <Arduino.h>
#include <atomic>
#include <freertos/queue.h>

#include "audio_eq.h"
#include "df_player.h"
#include "leds.h"
#include "management.h"
#include "net_radio.h"
#include "ota_guard.h"
#include "player_state.h"
#include "power.h"
#include "product.h"
#include "ui.h"

namespace {
enum class Item : uint8_t {
  Bluetooth, Radio, DFPlayer, Sound, Display, Ring,
  Mode, Sleep, Reboot, Reset, Exit, Back,
  Toggle, Previous, Next, Pair, Favorite, Station, Source, Repeat,
  Volume, Equalizer, DfEqualizer, Contrast, RingPower, RingLevel, RingEffect, RingColor
};
struct Entry {
  Item id;
  const char *label;
};

constexpr Entry root[] = {
    {Item::Bluetooth, "Bluetooth"}, {Item::DFPlayer, "DFPlayer"},
    {Item::Radio, "Internet radio"}, {Item::Sound, "Sound"},
    {Item::Display, "Display"}, {Item::Ring, "RGB ring"},
    {Item::Mode, "Change mode"}, {Item::Sleep, "Sleep"},
    {Item::Reboot, "Reboot"}, {Item::Reset, "Factory reset"}, {Item::Exit, "Exit"},
};
constexpr Entry bluetooth[] = {
    {Item::Toggle, "Play / pause"}, {Item::Previous, "Previous track"},
    {Item::Next, "Next track"}, {Item::Pair, "Open pairing"},
    {Item::Favorite, "Next favorite"}, {Item::Back, "Back"},
};
constexpr Entry radio[] = {
    {Item::Station, "Saved station"}, {Item::Toggle, "Start / stop"},
    {Item::Favorite, "Next favorite"}, {Item::Back, "Back"},
};
constexpr Entry dfplayer[] = {
    {Item::Toggle, "Play / pause"}, {Item::Previous, "Previous track"},
    {Item::Next, "Next track"}, {Item::Source, "Media source"},
    {Item::Repeat, "Repeat / shuffle"}, {Item::Favorite, "Next favorite"},
    {Item::Back, "Back"},
};
constexpr Entry sound[] = {
    {Item::Volume, "Volume"}, {Item::Equalizer, "EQ preset"},
    {Item::DfEqualizer, "DFPlayer EQ"}, {Item::Back, "Back"},
};
constexpr Entry display[] = {{Item::Contrast, "Brightness"}, {Item::Back, "Back"}};
constexpr Entry ring[] = {
    {Item::RingPower, "Ring power"}, {Item::RingLevel, "Ring brightness"},
    {Item::RingEffect, "Ring effect"}, {Item::RingColor, "Ring color"},
    {Item::Back, "Back"},
};

// Use the DFPlayer's current SD/USB selection and expose the repeat modes
// that need no folder number.
constexpr DfLoop repeats[] = {DF_LOOP_OFF, DF_LOOP_TRACK, DF_LOOP_ALL, DF_LOOP_RANDOM};
constexpr uint8_t ring_levels[] = {16, 32, 64, 96, 128, 192, 255};
constexpr const char *brightness[] = {"Low", "Medium", "High"};
struct RingColor { uint32_t rgb; const char *name; };
constexpr RingColor ring_colors[] = {
    {0xff0000, "Red"}, {0xff9900, "Amber"}, {0x00ff00, "Green"},
    {0x00ffff, "Cyan"}, {0x0000ff, "Blue"}, {0xff00ff, "Magenta"},
    {0xffffff, "White"},
};
constexpr uint8_t RING_COLOR_COUNT = sizeof(ring_colors) / sizeof(ring_colors[0]);

MenuButton button;
constexpr uint8_t GESTURE_QUEUE_SIZE = 8;
StaticQueue_t gesture_queue_storage;
uint8_t gesture_storage[GESTURE_QUEUE_SIZE * sizeof(ButtonGesture)];
QueueHandle_t gesture_queue;
std::atomic<bool> button_down{false};
bool menu_open;
bool editing;
bool changed;
bool rejected;
const Entry *group;
uint8_t group_count;
uint8_t root_index;
uint8_t group_index;
uint8_t value;
uint8_t original_value;
uint32_t last_press;

const Entry &selected() { return group ? group[group_index] : root[root_index]; }
Item section() { return root[root_index].id; }

bool visible(Item item) {
  const RadioMode mode = management_radio_mode();
  switch (item) {
    case Item::Bluetooth: return radio_mode_has_a2dp(mode);
    case Item::Radio: return radio_mode_has_wifi(mode) && net_radio_running();
    case Item::DFPlayer: return radio_mode_has_dfplayer(mode);
    case Item::Ring: return leds_present();
    case Item::Equalizer: return !radio_mode_has_dfplayer(mode);
    case Item::DfEqualizer: return radio_mode_has_dfplayer(mode);
    default: return true;
  }
}

template <size_t N>
void enter_group(const Entry (&entries)[N]) {
  group = entries;
  group_count = N;
  group_index = 0;
}

void next_item() {
  if (group) {
    do { group_index = (group_index + 1) % group_count; }
    while (!visible(group[group_index].id));
  } else {
    do { root_index = (root_index + 1) % (sizeof(root) / sizeof(root[0])); }
    while (!visible(root[root_index].id));
  }
}

template <typename T, size_t N>
T next_value(T current, const T (&choices)[N]) {
  for (T choice : choices) {
    if (choice > current) return choice;
  }
  return choices[0];
}

bool system_ready() {
  return !management_update_busy() && !ota_health_pending();
}

void display_menu() {
  if (!menu_open) {
    ui_set_button_menu({});
    return;
  }

  const Entry &entry = selected();
  UiMenuView view{};
  view.title = editing ? entry.label : group ? root[root_index].label
                                             : management_mode_name(management_radio_mode());
  const char *label = entry.label;
  view.hint = "Tap: next   Hold: select";
  if (editing) {
    view.hint = rejected ? "Unavailable; tap or retry" : "Tap: change   Hold: apply";
    switch (entry.id) {
      case Item::Volume:
        snprintf(view.value, sizeof(view.value), "%u%%", (value * 100u + 63u) / 127u);
        if (!rejected) view.hint = "Tap: change   Hold: done";
        break;
      case Item::Contrast:
        label = brightness[value];
        if (!rejected) view.hint = "Tap: change   Hold: save";
        break;
      case Item::RingPower: label = value ? "On" : "Off"; break;
      case Item::RingLevel:
        snprintf(view.value, sizeof(view.value), "%u%%", (value * 100u + 127u) / 255u);
        break;
      case Item::RingEffect: label = leds_effect_name(value); break;
      case Item::RingColor:
        label = value < RING_COLOR_COUNT ? ring_colors[value].name : "Current color";
        break;
      case Item::Equalizer: label = audio_eq_preset_name(value); break;
      case Item::DfEqualizer: label = df_eq_name(value); break;
      case Item::Source: label = df_source_name(static_cast<DfSource>(value)); break;
      case Item::Repeat: label = df_loop_name(static_cast<DfLoop>(value)); break;
      case Item::Station: {
        RadioStation station;
        label = "No saved stations";
        if (net_radio_station(value, &station))
          strlcpy(view.value, station.name, sizeof(view.value));
        break;
      }
      case Item::Mode:
        label = value == management_radio_mode() ? "Stay in this mode"
            : management_mode_name(static_cast<RadioMode>(value));
        if (!rejected) view.hint = "Tap: change   Hold: select";
        break;
      case Item::Sleep:
      case Item::Reboot:
      case Item::Reset:
        label = value ? entry.label : "Cancel";
        if (!rejected) view.hint = "Tap: change   Hold: select";
        break;
      default: break;
    }
  } else if (rejected) {
    view.hint = "Unavailable; tap or retry";
  }
  if (!view.value[0]) strlcpy(view.value, label, sizeof(view.value));
  ui_set_button_menu(view);
}

bool begin_edit(Item item) {
  switch (item) {
    case Item::Volume: {
      PlayerInfo player;
      ps_snapshot(&player);
      value = product_volume_limit(player.volume);
      break;
    }
    case Item::Contrast: value = ui_brightness_level(); break;
    case Item::RingPower:
    case Item::RingLevel:
    case Item::RingEffect: {
      LedConfig led;
      leds_get(&led);
      value = item == Item::RingPower ? led.enabled
              : item == Item::RingLevel ? led.brightness : led.effect;
      break;
    }
    case Item::RingColor: {
      LedConfig led;
      leds_get(&led);
      value = 0;
      while (value < RING_COLOR_COUNT && ring_colors[value].rgb != led.color) ++value;
      break;
    }
    case Item::Equalizer: {
      EqConfig eq;
      audio_eq_get(&eq);
      value = eq.enabled ? eq.preset : EQ_PRESET_FLAT;
      break;
    }
    case Item::Source:
    case Item::Repeat:
    case Item::DfEqualizer: {
      DfStatus df;
      if (!df_player_snapshot(&df) || !df.online) return false;
      value = item == Item::Source ? static_cast<uint8_t>(df.source)
              : item == Item::Repeat ? static_cast<uint8_t>(df.loop) : df.eq;
      break;
    }
    case Item::Station: {
      RadioStatus state;
      net_radio_snapshot(&state);
      value = state.station >= 0 && state.station < net_radio_station_count()
                  ? state.station : 0;
      break;
    }
    case Item::Mode: value = management_radio_mode(); break;
    default: value = 0; break;  // system actions open on Cancel
  }
  original_value = value;
  changed = false;
  editing = true;
  return true;
}

bool change_value(Item item) {
  switch (item) {
    case Item::Volume: {
      const uint8_t limit = product_volume_limit(127);
      const uint8_t next = value >= limit ? 0 : min(static_cast<int>(limit), value + 13);
      if (!management_media_action("volume", next)) return false;
      value = next;
      break;
    }
    case Item::Contrast:
      value = (value + 1) % 3;
      ui_set_brightness_level(value);
      break;
    case Item::RingLevel: value = next_value(value, ring_levels); break;
    case Item::RingEffect: value = (value + 1) % LED_FX_COUNT; break;
    case Item::RingColor: value = value >= RING_COLOR_COUNT - 1 ? 0 : value + 1; break;
    case Item::Equalizer: value = (value + 1) % EQ_PRESET_CUSTOM; break;
    case Item::DfEqualizer: value = (value + 1) % 6; break;
    case Item::Source: value = value == DF_SRC_SD ? DF_SRC_USB : DF_SRC_SD; break;
    case Item::Repeat: value = next_value(static_cast<DfLoop>(value), repeats); break;
    case Item::Station: {
      const uint8_t count = net_radio_station_count();
      if (!count) return false;
      value = (value + 1) % count;
      break;
    }
    case Item::Mode: value = (value + 1) % RADIO_MODE_COUNT; break;
    default: value = !value; break;  // ring power and action confirmation
  }
  changed = value != original_value;
  return true;
}

bool apply_setting(Item item) {
  if (item == Item::Station) return net_radio_play_station(value);
  if (!changed) return true;

  switch (item) {
    case Item::Contrast: return management_store_display_brightness(value);
    case Item::RingPower:
    case Item::RingLevel:
    case Item::RingEffect:
    case Item::RingColor: {
      LedConfig led;
      leds_get(&led);
      if (item == Item::RingPower) led.enabled = value;
      if (item == Item::RingLevel) led.brightness = value;
      if (item == Item::RingEffect) led.effect = value;
      if (item == Item::RingColor) led.color = ring_colors[value].rgb;
      leds_configure(led);
      management_store_leds();
      return true;
    }
    case Item::Equalizer: {
      EqConfig eq;
      audio_eq_get(&eq);
      eq.enabled = true;
      eq.preset = value;
      audio_eq_preset_gains(value, eq.gain);
      audio_eq_configure(eq);
      management_store_audio();
      return true;
    }
    case Item::DfEqualizer: return df_player_set_eq(value);
    case Item::Source: return df_player_set_source(static_cast<DfSource>(value));
    case Item::Repeat: return df_player_set_loop(static_cast<DfLoop>(value), 1);
    default: return true;
  }
}

bool transport(Item item) {
  if (section() == Item::Radio) return net_radio_toggle();
  if (section() == Item::DFPlayer) {
    if (net_radio_owns_dac()) return false;
    if (item == Item::Next) return df_player_next();
    if (item == Item::Previous) return df_player_previous();
    return df_player_toggle();
  }
  return management_media_action(item == Item::Next ? "next"
      : item == Item::Previous ? "previous" : "toggle", 0);
}

void select_item(Item item) {
  switch (item) {
    case Item::Bluetooth: enter_group(bluetooth); break;
    case Item::Radio: enter_group(radio); break;
    case Item::DFPlayer: enter_group(dfplayer); break;
    case Item::Sound: enter_group(sound); break;
    case Item::Display: enter_group(display); break;
    case Item::Ring: enter_group(ring); break;
    case Item::Back: group = nullptr; break;
    case Item::Exit: menu_open = false; break;
    case Item::Next:
    case Item::Previous:
    case Item::Toggle: rejected = !transport(item); break;
    case Item::Pair:
      product_pairing_window();
      ui_show_system_status(UI_STATUS_SUCCESS, "Bluetooth pairing", "Open for 2 minutes", -1, 1500);
      break;
    case Item::Favorite: product_next_favorite(); break;
    default: rejected = !begin_edit(item); break;
  }
}

// Returns true only for a confirmed factory reset, which shares the headless
// reset path in main.cpp.
bool finish_edit(Item item) {
  if (item == Item::Mode || item == Item::Sleep || item == Item::Reboot ||
      item == Item::Reset) {
    if (!changed) {
      editing = false;
      return false;
    }
    if (!system_ready()) {
      rejected = true;
      return false;
    }
    if (item == Item::Sleep && !power_sleep_now()) {
      rejected = true;
      return false;
    }
    menu_open = false;
    display_menu();
    if (item == Item::Mode) management_switch_mode(static_cast<RadioMode>(value));
    if (item == Item::Reboot) management_reboot();
    return item == Item::Reset;
  }

  rejected = !apply_setting(item);
  editing = rejected;
  return false;
}
}  // namespace

void button_menu_begin() {
  if (PIN_UI_BUTTON < 0) return;
  gesture_queue = xQueueCreateStatic(GESTURE_QUEUE_SIZE, sizeof(ButtonGesture),
                                     gesture_storage, &gesture_queue_storage);
}

void button_menu_sample(uint32_t now) {
  if (!gesture_queue) return;
  const ButtonGesture gesture = button.poll(digitalRead(PIN_UI_BUTTON) == LOW, now);
  button_down.store(button.down());
  if (gesture == ButtonGesture::None) return;
  ui_button_activity(now);
  xQueueSend(gesture_queue, &gesture, 0);
}

bool button_menu_tick() {
  if (!gesture_queue) return false;
  const uint32_t now = millis();
  ButtonGesture gesture;
  if (xQueueReceive(gesture_queue, &gesture, 0) != pdTRUE) {
    if (menu_open && !button_down.load() && now - last_press >= UI_MENU_TIMEOUT_MS) {
      if (editing && selected().id == Item::Contrast)
        ui_set_brightness_level(original_value);
      menu_open = false;
      display_menu();
    }
    return false;
  }

  last_press = now;
  rejected = false;
  bool reset = false;
  if (!menu_open) {
    if (gesture == ButtonGesture::Tap) {
      ui_button_next_screen();
      return false;
    }
    menu_open = true;
    editing = false;
    group = nullptr;
    root_index = 0;
    if (!visible(root[root_index].id)) next_item();
  } else if (editing) {
    if (gesture == ButtonGesture::Tap) rejected = !change_value(selected().id);
    else reset = finish_edit(selected().id);
  } else if (gesture == ButtonGesture::Tap) {
    next_item();
  } else {
    select_item(selected().id);
  }
  display_menu();
  return reset;
}
