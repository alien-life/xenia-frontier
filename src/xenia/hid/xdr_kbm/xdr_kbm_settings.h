/**
 * XeniaDestiny (KBM, XeniaDestiny/research/kbm/PLAN_KBM.md): the player's mouse-and-keyboard settings - the actions, the key codes,
 * the mouse settings and the bindings - shared by the driver (hid/xdr_kbm) and the in-game settings page (app/xdr_kbm_settings).
 * Not part of upstream Xenia.
 *
 * The live settings start from the built-in layout and the --xdr_kbm_* options, then the settings file (<storage root>/xdr_kbm.txt,
 * written by the settings page; the same format as a --xdr_kbm_bindings file plus the mouse lines) overrides them.
 */

#ifndef XENIA_HID_XDR_KBM_XDR_KBM_SETTINGS_H_
#define XENIA_HID_XDR_KBM_XDR_KBM_SETTINGS_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace xe {
namespace hid {
namespace xdr_kbm {

enum Action : uint8_t {
  kMoveForward,
  kMoveBack,
  kMoveLeft,
  kMoveRight,
  kWalk,
  kFire,
  kAim,
  kJump,
  kCrouch,
  kSprint,
  kReload,
  kInteract,
  kGrenade,
  kMelee,
  kSuper,
  kWeaponSwitch,
  kHeavy,
  kGhost,
  kEmoteUp,
  kEmoteDown,
  kEmoteLeft,
  kEmoteRight,
  kMenu,
  kHighlight,
  kPadX,         // the keys named like the pad's buttons, as the game's prompts show them (the user, 2026-10-28)
  kPadY,
  kPadB,
  kPadStart,     // the pad's Start in every mode, orbit included (F1; the user, 2026-10-29: "f1 always acting as start")
  kSwordLight,   // the raid sword in hand: its light swing (RB) and heavy attack (RT) on the mouse
  kSwordHeavy,
  kCaptureToggle,
  kActionCount
};

// Key codes: evdev codes (linux/input-event-codes.h; Windows scancodes are mapped to them) below 256, then the mouse.
constexpr uint16_t kCodeMouse1 = 256;  // left
constexpr uint16_t kCodeMouse2 = 257;  // right
constexpr uint16_t kCodeMouse3 = 258;  // middle
constexpr uint16_t kCodeMouse4 = 259;  // side, back
constexpr uint16_t kCodeMouse5 = 260;  // side, forward
constexpr uint16_t kCodeWheelUp = 261;
constexpr uint16_t kCodeWheelDown = 262;
constexpr uint16_t kCodeCount = 264;
constexpr uint16_t kCodeEscape = 1, kCodeBackspace = 14, kCodeDelete = 111;

constexpr size_t kMaxBind = 4;  // keys per action

struct Settings {
  double sens = 0.04;       // degrees of turn per mouse count at the reference FOV
  double ads_mult = 1.0;    // an extra multiplier while zoomed in
  double menu_gain = 1.0;   // menu cursor pixels (of the game's 1280x720) per mouse count
  bool invert_y = false;
  std::array<std::array<uint16_t, kMaxBind>, kActionCount> bindings = {};
};

const char* ActionName(int action);   // the settings file's name ("move_forward")
const char* ActionLabel(int action);  // shown on the settings page ("Move forward")
std::string KeyLabel(uint16_t code);  // "W", "Mouse 4", "Wheel up"; "" for 0

// The live settings. SetSettings applies them from the next frame and writes the settings file.
Settings GetSettings();
void SetSettings(const Settings& settings);
void ApplySettings(const Settings& settings);  // the same without writing the file (a slider while it is dragged)
Settings DefaultSettings();  // the built-in layout with the --xdr_kbm_* options (the page's "Reset")
void SetSettingsPath(const std::filesystem::path& path);  // the app, before the input drivers are set up
std::filesystem::path SettingsPath();

// Rebinding from the settings page: the next key, mouse button or wheel detent in the window goes to (action, slot). Esc cancels,
// Backspace / Delete clears the slot.
void BeginRebind(int action, int slot);
void CancelRebind();
bool RebindPending(int* action, int* slot);

// The settings page and the mouse.
bool DriverActive();                 // the driver is set up (--xdr_kbm)
bool MouseCaptured();
void SetUiWantsMouse(bool want);     // an ImGui window is under the cursor: a click there does not capture the mouse
void SetCaptureListener(std::function<void(bool captured)> listener);  // UI thread, on every capture change
void SetPageRequestHandler(std::function<void(bool open)> handler);     // the page registers it (test scripts open / close it)

}  // namespace xdr_kbm
}  // namespace hid
}  // namespace xe

#endif  // XENIA_HID_XDR_KBM_XDR_KBM_SETTINGS_H_
