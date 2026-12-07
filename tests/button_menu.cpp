#include "button_menu.h"

#include <cassert>
#include <cstdio>
#include <limits>

int main() {
  using Gesture = ButtonGesture;

  // An unstable press and release never become a tap.
  MenuButton bounce;
  assert(bounce.poll(true, 100) == Gesture::None);
  assert(bounce.poll(false, 110) == Gesture::None);
  assert(bounce.poll(false, 150) == Gesture::None);

  // A bouncing release produces exactly one tap.
  MenuButton tap;
  assert(tap.poll(true, 100) == Gesture::None);
  assert(tap.poll(true, 130) == Gesture::None);
  assert(tap.poll(false, 200) == Gesture::None);
  assert(tap.poll(true, 210) == Gesture::None);
  assert(tap.poll(false, 215) == Gesture::None);
  assert(tap.poll(false, 240) == Gesture::Tap);
  assert(tap.poll(false, 300) == Gesture::None);

  // A long press selects once, after release, even if held for several seconds.
  MenuButton hold;
  assert(hold.poll(true, 100) == Gesture::None);
  assert(hold.poll(true, 130) == Gesture::None);
  assert(hold.poll(true, 800) == Gesture::None);
  assert(hold.poll(true, 15000) == Gesture::None);
  assert(hold.poll(false, 15100) == Gesture::None);
  assert(hold.poll(false, 15130) == Gesture::Hold);
  assert(hold.poll(false, 20000) == Gesture::None);

  // Gesture duration is based on the physical edges, including across wrap.
  MenuButton wrapped;
  const uint32_t start = std::numeric_limits<uint32_t>::max() - 400;
  assert(wrapped.poll(true, start) == Gesture::None);
  assert(wrapped.poll(true, start + UI_BTN_DEBOUNCE_MS) == Gesture::None);
  assert(wrapped.poll(false, start + UI_BTN_LONG_MS) == Gesture::None);
  assert(wrapped.poll(false, start + UI_BTN_LONG_MS + UI_BTN_DEBOUNCE_MS) == Gesture::Hold);
  std::puts("BOOT button: debounce, tap, hold, release, and millis wrap passed");
}
