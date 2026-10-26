/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_HID_INPUT_SYSTEM_H_
#define XENIA_HID_INPUT_SYSTEM_H_

#include <cstdint>
#include <memory>
#include <vector>

#include "xenia/hid/input.h"
#include "xenia/hid/input_driver.h"
#include "xenia/xbox.h"

namespace xe {
namespace ui {
class Window;
}  // namespace ui
}  // namespace xe

namespace xe {
namespace hid {

// XeniaDestiny (PT5-E1b): the last pad state the game read for user 0 through InputSystem::GetState (the notice's hold prompt
// reads the X button here, so an agent's scripted pad and a real pad both count). `seq` counts the reads; the buttons are the
// X_INPUT_GAMEPAD bits. Recorded only when XDR_NOTICE is set (one relaxed atomic store per read; nothing otherwise).
struct XdrPadSample {
  uint16_t buttons = 0;
  uint64_t seq = 0;
};
XdrPadSample XdrLastPadUser0();

// XeniaDestiny (CHAT-C): the chat box is open and owns the keyboard: keyboard-to-pad drivers (winkey) report a neutral pad and no
// keystrokes while this is true. A controller stays live. Set on the UI thread by the chat overlay; false unless the chat is open.
void XdrSetKeyboardCaptured(bool captured);
bool XdrKeyboardCaptured();

class InputSystem {
 public:
  explicit InputSystem(xe::ui::Window* window);
  ~InputSystem();

  xe::ui::Window* window() const { return window_; }

  X_STATUS Setup();

  void AddDriver(std::unique_ptr<InputDriver> driver);

  X_RESULT GetCapabilities(uint32_t user_index, uint32_t flags,
                           X_INPUT_CAPABILITIES* out_caps);
  X_RESULT GetState(uint32_t user_index, X_INPUT_STATE* out_state);
  X_RESULT SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration);
  X_RESULT GetKeystroke(uint32_t user_index, uint32_t flags,
                        X_INPUT_KEYSTROKE* out_keystroke);

 private:
  xe::ui::Window* window_ = nullptr;

  std::vector<std::unique_ptr<InputDriver>> drivers_;
};

}  // namespace hid
}  // namespace xe

#endif  // XENIA_HID_INPUT_SYSTEM_H_
