/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/hid/input_system.h"

#include <atomic>
#include <cstdlib>

#include "xenia/apu/xdr_audio_diag.h"  // XeniaDestiny (AU2): end-to-end audio probe (XDR_AUDIO_DIAG only)
#include "xenia/base/profiling.h"
#include "xenia/hid/hid_flags.h"
#include "xenia/hid/input_driver.h"

namespace xe {
namespace hid {

// XeniaDestiny (PT5-E1b): see XdrPadSample in input_system.h.
namespace {
std::atomic<uint16_t> g_xdr_buttons{0};
std::atomic<uint64_t> g_xdr_seq{0};
const bool g_xdr_record = [] {
  const char* v = std::getenv("XDR_NOTICE");
  return v != nullptr && *v != '\0';
}();
}  // namespace

// XeniaDestiny (CHAT-C)
namespace {
std::atomic<bool> g_xdr_keyboard_captured{false};
}  // namespace

void XdrSetKeyboardCaptured(bool captured) { g_xdr_keyboard_captured.store(captured, std::memory_order_relaxed); }

bool XdrKeyboardCaptured() { return g_xdr_keyboard_captured.load(std::memory_order_relaxed); }

XdrPadSample XdrLastPadUser0() {
  XdrPadSample out;
  out.buttons = g_xdr_buttons.load(std::memory_order_relaxed);
  out.seq = g_xdr_seq.load(std::memory_order_relaxed);
  return out;
}

InputSystem::InputSystem(xe::ui::Window* window) : window_(window) {}

InputSystem::~InputSystem() = default;

X_STATUS InputSystem::Setup() { return X_STATUS_SUCCESS; }

void InputSystem::AddDriver(std::unique_ptr<InputDriver> driver) {
  drivers_.push_back(std::move(driver));
}

X_RESULT InputSystem::GetCapabilities(uint32_t user_index, uint32_t flags,
                                      X_INPUT_CAPABILITIES* out_caps) {
  SCOPE_profile_cpu_f("hid");

  bool any_connected = false;
  for (auto& driver : drivers_) {
    X_RESULT result = driver->GetCapabilities(user_index, flags, out_caps);
    if (result != X_ERROR_DEVICE_NOT_CONNECTED) {
      any_connected = true;
    }
    if (result == X_ERROR_SUCCESS) {
      return result;
    }
  }
  return any_connected ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::GetState(uint32_t user_index, X_INPUT_STATE* out_state) {
  SCOPE_profile_cpu_f("hid");

  bool any_connected = false;
  for (auto& driver : drivers_) {
    X_RESULT result = driver->GetState(user_index, out_state);
    if (result != X_ERROR_DEVICE_NOT_CONNECTED) {
      any_connected = true;
    }
    if (result == X_ERROR_SUCCESS) {
      if (g_xdr_record && out_state && (user_index & 0xFF) == 0) {
        // XeniaDestiny (PT5-E1b): the notice's hold prompt reads the X button of user 0 here (xdr_notice_overlay.cc).
        g_xdr_buttons.store(static_cast<uint16_t>(out_state->gamepad.buttons), std::memory_order_relaxed);
        g_xdr_seq.fetch_add(1, std::memory_order_relaxed);
      }
      if (out_state && (user_index & 0xFF) == 0 && xe::apu::xdr_audio::On()) {
        // XeniaDestiny (AU2): the right trigger edge the guest sees (end-to-end audio probe).
        xe::apu::xdr_audio::OnInputRt(out_state->gamepad.right_trigger);
      }
      return result;
    }
  }
  return any_connected ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::SetState(uint32_t user_index,
                               X_INPUT_VIBRATION* vibration) {
  SCOPE_profile_cpu_f("hid");

  bool any_connected = false;
  for (auto& driver : drivers_) {
    X_RESULT result = driver->SetState(user_index, vibration);
    if (result != X_ERROR_DEVICE_NOT_CONNECTED) {
      any_connected = true;
    }
    if (result == X_ERROR_SUCCESS) {
      return result;
    }
  }
  return any_connected ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT InputSystem::GetKeystroke(uint32_t user_index, uint32_t flags,
                                   X_INPUT_KEYSTROKE* out_keystroke) {
  SCOPE_profile_cpu_f("hid");

  bool any_connected = false;
  for (auto& driver : drivers_) {
    X_RESULT result = driver->GetKeystroke(user_index, flags, out_keystroke);
    if (result != X_ERROR_DEVICE_NOT_CONNECTED) {
      any_connected = true;
    }
    if (result == X_ERROR_SUCCESS || result == X_ERROR_EMPTY) {
      return result;
    }
  }
  return any_connected ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

}  // namespace hid
}  // namespace xe
