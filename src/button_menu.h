#pragma once

#include <stdint.h>

#include "ui_config.h"

enum class ButtonGesture : uint8_t { None, Tap, Hold };

// Report one gesture on release. This also keeps GPIO0 high before a menu
// action that restarts the ESP32.
class MenuButton {
 public:
  ButtonGesture poll(bool down, uint32_t now) {
    if (down != raw_down_) {
      raw_down_ = down;
      edge_at_ = now;
    }
    if (down == stable_down_ || now - edge_at_ < UI_BTN_DEBOUNCE_MS)
      return ButtonGesture::None;

    stable_down_ = down;
    if (down) {
      pressed_at_ = edge_at_;
      return ButtonGesture::None;
    }
    return edge_at_ - pressed_at_ >= UI_BTN_LONG_MS ? ButtonGesture::Hold
                                                   : ButtonGesture::Tap;
  }

  bool down() const { return raw_down_ || stable_down_; }

 private:
  uint32_t edge_at_{};
  uint32_t pressed_at_{};
  bool raw_down_{};
  bool stable_down_{};
};

/// Polls the OLED menu from loop(). Returns true after the user confirms reset.
bool button_menu_tick();

/// Samples the GPIO on the display task, which runs during network requests.
void button_menu_begin();
void button_menu_sample(uint32_t now);
