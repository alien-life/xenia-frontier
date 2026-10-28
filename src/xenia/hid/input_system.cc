/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/hid/input_system.h"

#include <algorithm>  // XeniaDestiny (KBM)
#include <atomic>
#include <cstdlib>
#include <cstring>  // XeniaDestiny (KBM)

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
std::atomic<bool> g_xdr_settings_open{false};  // XeniaDestiny (KBM): the settings page (app/xdr_kbm_settings)
}  // namespace

void XdrSetKeyboardCaptured(bool captured) { g_xdr_keyboard_captured.store(captured, std::memory_order_relaxed); }

void XdrSetSettingsOpen(bool open) { g_xdr_settings_open.store(open, std::memory_order_relaxed); }

bool XdrKeyboardCaptured() {
  return g_xdr_keyboard_captured.load(std::memory_order_relaxed) || g_xdr_settings_open.load(std::memory_order_relaxed);
}

// XeniaDestiny (KBM)
namespace {
std::atomic<uint64_t> g_xdr_pad_activity{0};
std::atomic<uint32_t> g_xdr_merged_right{0};  // user 0's last merged right stick (rx low 16 bits, ry high), for XDR_KBM_DIAG
std::atomic<bool> g_xdr_kbm_captured{false};

// A pad read counts as activity when a button is down, a trigger is past a third of its travel or a stick is past a quarter
// (resting sticks drift, so the dead zone is generous).
bool XdrPadMoved(const X_INPUT_GAMEPAD& g) {
  auto past = [](int v) { return v > 8192 || v < -8192; };
  return uint16_t(g.buttons) != 0 || g.left_trigger > 85 || g.right_trigger > 85 || past(int16_t(g.thumb_lx)) ||
         past(int16_t(g.thumb_ly)) || past(int16_t(g.thumb_rx)) || past(int16_t(g.thumb_ry));
}
}  // namespace

uint64_t XdrPadActivity() { return g_xdr_pad_activity.load(std::memory_order_relaxed); }

void XdrLastMergedRightStick(int16_t* rx, int16_t* ry) {
  uint32_t v = g_xdr_merged_right.load(std::memory_order_relaxed);
  *rx = int16_t(v & 0xFFFF);
  *ry = int16_t(v >> 16);
}

void XdrSetKbmCaptured(bool captured) { g_xdr_kbm_captured.store(captured, std::memory_order_relaxed); }

bool XdrKbmCaptured() { return g_xdr_kbm_captured.load(std::memory_order_relaxed); }

X_RESULT InputSystem::XdrMergedGetState(uint32_t user_index, X_INPUT_STATE* out_state) {
  bool any_connected = false, any_success = false, pad_moved = false;
  X_INPUT_GAMEPAD merged = {};
  int lx = 0, ly = 0, rx = 0, ry = 0;
  auto magnitude = [](int x, int y) { return int64_t(x) * x + int64_t(y) * y; };
  for (auto& driver : drivers_) {
    X_INPUT_STATE state = {};
    X_RESULT result = driver->GetState(user_index, &state);
    if (result != X_ERROR_DEVICE_NOT_CONNECTED) {
      any_connected = true;
    }
    if (result != X_ERROR_SUCCESS) {
      continue;
    }
    any_success = true;
    const X_INPUT_GAMEPAD& g = state.gamepad;
    if (!driver->XdrIsKbm() && XdrPadMoved(g)) {
      pad_moved = true;
    }
    merged.buttons = uint16_t(uint16_t(merged.buttons) | uint16_t(g.buttons));
    merged.left_trigger = std::max(merged.left_trigger, g.left_trigger);
    merged.right_trigger = std::max(merged.right_trigger, g.right_trigger);
    if (magnitude(g.thumb_lx, g.thumb_ly) > magnitude(lx, ly)) {
      lx = g.thumb_lx;
      ly = g.thumb_ly;
    }
    if (magnitude(g.thumb_rx, g.thumb_ry) > magnitude(rx, ry)) {
      rx = g.thumb_rx;
      ry = g.thumb_ry;
    }
  }
  if (!any_success) {
    return any_connected ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
  }
  merged.thumb_lx = int16_t(lx);
  merged.thumb_ly = int16_t(ly);
  merged.thumb_rx = int16_t(rx);
  merged.thumb_ry = int16_t(ry);
  if ((user_index & 0xFF) == 0 && pad_moved) {
    g_xdr_pad_activity.fetch_add(1, std::memory_order_relaxed);
  }
  if ((user_index & 0xFF) == 0) {
    g_xdr_merged_right.store(uint32_t(uint16_t(rx)) | (uint32_t(uint16_t(ry)) << 16), std::memory_order_relaxed);
  }
  // XInput semantics: the packet number changes exactly when the state does.
  uint32_t u = user_index & 3;
  if (std::memcmp(&merged, &xdr_last_[u], sizeof(merged)) != 0) {
    xdr_last_[u] = merged;
    ++xdr_packet_[u];
  }
  if (out_state) {
    out_state->packet_number = xdr_packet_[u];
    out_state->gamepad = merged;
  }
  return X_ERROR_SUCCESS;
}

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
  if (driver->XdrIsKbm()) {
    xdr_merge_ = true;  // XeniaDestiny (KBM)
  }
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

  // XeniaDestiny (KBM): merged read; the hooks below see the merged state.
  if (xdr_merge_) {
    X_RESULT result = XdrMergedGetState(user_index, out_state);
    if (result == X_ERROR_SUCCESS && out_state && (user_index & 0xFF) == 0) {
      if (g_xdr_record) {
        g_xdr_buttons.store(static_cast<uint16_t>(out_state->gamepad.buttons), std::memory_order_relaxed);
        g_xdr_seq.fetch_add(1, std::memory_order_relaxed);
      }
      if (xe::apu::xdr_audio::On()) {
        xe::apu::xdr_audio::OnInputRt(out_state->gamepad.right_trigger);
      }
    }
    return result;
  }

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
