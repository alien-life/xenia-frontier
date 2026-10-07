/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/hid/nop/nop_input_driver.h"

#include "xenia/hid/hid_flags.h"

// XeniaDestiny: optional scripted virtual pad for headless runs.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "xenia/base/logging.h"

namespace xe {
namespace hid {
namespace nop {

NopInputDriver::NopInputDriver(xe::ui::Window* window, size_t window_z_order)
    : InputDriver(window, window_z_order) {}

NopInputDriver::~NopInputDriver() = default;

X_STATUS NopInputDriver::Setup() { return X_STATUS_SUCCESS; }

// TODO(benvanik): spoof a device so that games don't stop waiting for
//     a controller to be plugged in.

// XeniaDestiny: with the environment variable XDR_FAKE_PAD=1, user 0 has a
// connected gamepad (headless runs have no host pads). XDR_PAD_SCRIPT is a
// comma-separated list of "<seconds>:<buttons hex>:<milliseconds>[:<lx>:<ly>]"
// presses (lx/ly: left stick, decimal -32768..32767, held for the duration),
// timed from the first GetState call, e.g. "20:0010:300,30:1000:300" presses
// START at 20 s and A at 30 s.
namespace {
struct XdrPress {
  double at_s;
  uint16_t buttons;
  double dur_s;
  int16_t lx;  // XeniaDestiny: optional left stick (":<lx>:<ly>", decimal)
  int16_t ly;
  // XeniaDestiny: optional right stick and triggers after the left stick
  // (":<rx>:<ry>:<lt>:<rt>", stick decimal, triggers 0..255).
  int16_t rx = 0;
  int16_t ry = 0;
  uint8_t lt = 0;
  uint8_t rt = 0;
};
int16_t XdrClampStick(int v) {
  return int16_t(std::max(-32768, std::min(32767, v)));
}
uint8_t XdrClampTrigger(int v) { return uint8_t(std::max(0, std::min(255, v))); }
bool XdrFakePad() {
  static const bool enabled = [] {
    const char* v = std::getenv("XDR_FAKE_PAD");
    return v && v[0] == '1';
  }();
  return enabled;
}
const std::vector<XdrPress>& XdrPresses() {
  static const std::vector<XdrPress> presses = [] {
    std::vector<XdrPress> out;
    const char* v = std::getenv("XDR_PAD_SCRIPT");
    if (!v) return out;
    std::string str(v);
    size_t pos = 0;
    while (pos < str.size()) {
      size_t end = str.find(',', pos);
      if (end == std::string::npos) end = str.size();
      std::string item = str.substr(pos, end - pos);
      double at = 0, dur_ms = 200;
      unsigned int buttons = 0;
      int lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
      if (std::sscanf(item.c_str(), "%lf:%x:%lf:%d:%d:%d:%d:%d:%d", &at,
                      &buttons, &dur_ms, &lx, &ly, &rx, &ry, &lt, &rt) >= 2) {
        XdrPress press{at, uint16_t(buttons), dur_ms / 1000.0,
                       XdrClampStick(lx), XdrClampStick(ly)};
        press.rx = XdrClampStick(rx);
        press.ry = XdrClampStick(ry);
        press.lt = XdrClampTrigger(lt);
        press.rt = XdrClampTrigger(rt);
        out.push_back(press);
      }
      pos = end + 1;
    }
    return out;
  }();
  return presses;
}
// XeniaDestiny: XDR_PAD_LIVE=<file>: presses appended to that file while the
// game runs, one per line "<buttons hex>:<milliseconds>[:<lx>:<ly>]", start
// when the line is read (checked every 100 ms). Lets an agent drive the pad
// closed-loop (screenshot, decide, append) where XDR_PAD_SCRIPT is fixed.
void XdrPollLive(double t, std::vector<XdrPress>& live) {
  static const char* path = std::getenv("XDR_PAD_LIVE");
  static double next_check = 0;
  static long offset = 0;
  static std::string partial;
  if (!path || !path[0] || t < next_check) return;
  next_check = t + 0.1;
  FILE* f = std::fopen(path, "rb");
  if (!f) return;
  if (std::fseek(f, offset, SEEK_SET) == 0) {
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
      offset += long(n);
      partial.append(buf, n);
    }
  }
  std::fclose(f);
  size_t nl;
  while ((nl = partial.find('\n')) != std::string::npos) {
    std::string line = partial.substr(0, nl);
    partial.erase(0, nl + 1);
    double dur_ms = 200;
    unsigned int buttons = 0;
    int lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
    if (std::sscanf(line.c_str(), "%x:%lf:%d:%d:%d:%d:%d:%d", &buttons,
                    &dur_ms, &lx, &ly, &rx, &ry, &lt, &rt) >= 1) {
      XdrPress press{t, uint16_t(buttons), dur_ms / 1000.0, XdrClampStick(lx),
                     XdrClampStick(ly)};
      press.rx = XdrClampStick(rx);
      press.ry = XdrClampStick(ry);
      press.lt = XdrClampTrigger(lt);
      press.rt = XdrClampTrigger(rt);
      live.push_back(press);
      XELOGI("XDR: live pad '{}' at {:.1f} s", line, t);
    }
  }
  // Drop finished live presses.
  live.erase(std::remove_if(live.begin(), live.end(),
                            [t](const XdrPress& p) {
                              return t >= p.at_s + p.dur_s;
                            }),
             live.end());
}
}  // namespace

X_RESULT NopInputDriver::GetCapabilities(uint32_t user_index, uint32_t flags,
                                         X_INPUT_CAPABILITIES* out_caps) {
  if (XdrFakePad() && user_index == 0) {
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->type = 0x01;      // XINPUT_DEVTYPE_GAMEPAD
    out_caps->sub_type = 0x01;  // XINPUT_DEVSUBTYPE_GAMEPAD
    out_caps->gamepad.buttons = 0xF3FF;
    out_caps->gamepad.left_trigger = 0xFF;
    out_caps->gamepad.right_trigger = 0xFF;
    out_caps->gamepad.thumb_lx = int16_t(0xFFC0);
    out_caps->gamepad.thumb_ly = int16_t(0xFFC0);
    out_caps->gamepad.thumb_rx = int16_t(0xFFC0);
    out_caps->gamepad.thumb_ry = int16_t(0xFFC0);
    out_caps->vibration.left_motor_speed = 0xFFFF;
    out_caps->vibration.right_motor_speed = 0xFFFF;
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT NopInputDriver::GetState(uint32_t user_index,
                                  X_INPUT_STATE* out_state) {
  if (XdrFakePad() && user_index == 0) {
    static std::mutex xdr_mutex;  // XeniaDestiny: the live list and the statics below
    std::lock_guard<std::mutex> xdr_lock(xdr_mutex);
    static const auto t0 = std::chrono::steady_clock::now();
    static uint32_t packet = 1;
    static uint16_t last_buttons = 0;
    double t = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                             t0)
                   .count();
    uint16_t buttons = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    uint8_t lt = 0, rt = 0;
    static std::vector<XdrPress> live;  // XeniaDestiny: XDR_PAD_LIVE
    XdrPollLive(t, live);
    std::vector<const XdrPress*> active;
    for (const auto& p : XdrPresses()) active.push_back(&p);
    for (const auto& p : live) active.push_back(&p);
    for (const XdrPress* pp : active) {
      const XdrPress& p = *pp;
      if (t >= p.at_s && t < p.at_s + p.dur_s) {
        buttons |= p.buttons;
        if (p.lx || p.ly) {
          lx = p.lx;
          ly = p.ly;
        }
        if (p.rx || p.ry) {
          rx = p.rx;
          ry = p.ry;
        }
        lt = std::max(lt, p.lt);
        rt = std::max(rt, p.rt);
      }
    }
    static int16_t last_lx = 0, last_ly = 0, last_rx = 0, last_ry = 0;
    static uint8_t last_lt = 0, last_rt = 0;
    if (buttons != last_buttons || lx != last_lx || ly != last_ly ||
        rx != last_rx || ry != last_ry || lt != last_lt || rt != last_rt) {
      XELOGI(
          "XDR: virtual pad buttons {:04X} stick {},{} rstick {},{} lt {} rt "
          "{} at {:.1f} s",
          buttons, lx, ly, rx, ry, lt, rt, t);
      last_buttons = buttons;
      last_lx = lx;
      last_ly = ly;
      last_rx = rx;
      last_ry = ry;
      last_lt = lt;
      last_rt = rt;
      ++packet;
    }
    std::memset(out_state, 0, sizeof(*out_state));
    out_state->packet_number = packet;
    out_state->gamepad.buttons = buttons;
    out_state->gamepad.thumb_lx = lx;
    out_state->gamepad.thumb_ly = ly;
    out_state->gamepad.thumb_rx = rx;
    out_state->gamepad.thumb_ry = ry;
    out_state->gamepad.left_trigger = lt;
    out_state->gamepad.right_trigger = rt;
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT NopInputDriver::SetState(uint32_t user_index,
                                  X_INPUT_VIBRATION* vibration) {
  if (XdrFakePad() && user_index == 0) {
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT NopInputDriver::GetKeystroke(uint32_t user_index, uint32_t flags,
                                      X_INPUT_KEYSTROKE* out_keystroke) {
  return X_ERROR_DEVICE_NOT_CONNECTED;
}

}  // namespace nop
}  // namespace hid
}  // namespace xe
