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
// XeniaDestiny (KBM): the mouse-and-keyboard settings page is open: the same as the chat box for the keys (XdrKeyboardCaptured is
// either), kept apart so the chat closing does not end it.
void XdrSetSettingsOpen(bool open);
bool XdrKeyboardCaptured();

// XeniaDestiny (KBM, research/kbm/PLAN_KBM.md 3.1): with a mouse-and-keyboard driver loaded, GetState merges the drivers' states
// (buttons OR'd; each stick and each trigger from the driver with the larger value) instead of returning the first driver's, so
// a pad and the keyboard work side by side. XdrPadActivity counts the user-0 reads in which a pad (any driver but the KBM one)
// was moved or pressed; the KBM driver compares it with its own input to pick the active device (the last one used).
// XdrKbmActive: the KBM driver is loaded and the mouse is captured (EmulatorWindow then leaves Esc to the game).
uint64_t XdrPadActivity();
// XeniaDestiny (KBM): user 0's last merged right stick (XDR_KBM_DIAG lines: a connected pad's stick shows here while the mouse plays).
void XdrLastMergedRightStick(int16_t* rx, int16_t* ry);
void XdrSetKbmCaptured(bool captured);
bool XdrKbmCaptured();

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
  // XeniaDestiny (KBM): the merged read (see XdrPadActivity).
  X_RESULT XdrMergedGetState(uint32_t user_index, X_INPUT_STATE* out_state);

  xe::ui::Window* window_ = nullptr;

  std::vector<std::unique_ptr<InputDriver>> drivers_;
  bool xdr_merge_ = false;  // XeniaDestiny (KBM): a KBM driver was added
  uint32_t xdr_packet_[4] = {};
  X_INPUT_GAMEPAD xdr_last_[4] = {};
};

}  // namespace hid
}  // namespace xe

#endif  // XENIA_HID_INPUT_SYSTEM_H_
