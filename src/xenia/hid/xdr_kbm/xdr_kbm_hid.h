/**
 * XeniaDestiny (KBM, XeniaDestiny/research/kbm/PLAN_KBM.md): the mouse-and-keyboard input driver. Not part of upstream Xenia.
 */

#ifndef XENIA_HID_XDR_KBM_XDR_KBM_HID_H_
#define XENIA_HID_XDR_KBM_XDR_KBM_HID_H_

#include <cstdint>
#include <functional>
#include <memory>

#include "xenia/hid/input_system.h"

namespace xe {
namespace hid {
namespace xdr_kbm {

// The driver is created only with --xdr_kbm (otherwise Setup fails and the factory drops it).
std::unique_ptr<InputDriver> Create(xe::ui::Window* window, size_t window_z_order);

// Guest memory for the look patch's words (patches/game/kbm_look.json); the app sets it once the emulator exists. Until then (and
// whenever the patch is not applied) the mouse drives the right stick instead.
void SetGuestMemory(std::function<uint8_t*(uint32_t guest_address)> translate);

// Whether [address, address + length) is committed and readable guest memory (the menu cursor object the game publishes is checked
// before it is read).
void SetGuestReadable(std::function<bool(uint32_t address, uint32_t length)> readable);

// The active device (true = mouse and keyboard, false = a pad), told on every change and once a minute, on the UI thread: the app
// reports it to the server (the notice link's `input_mode` event; PLAN_KBM D2: other players see what a player uses).
void SetModeListener(std::function<void(bool kbm)> listener);

}  // namespace xdr_kbm
}  // namespace hid
}  // namespace xe

#endif  // XENIA_HID_XDR_KBM_XDR_KBM_HID_H_
