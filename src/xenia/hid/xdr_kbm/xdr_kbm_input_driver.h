/**
 * XeniaDestiny (KBM, XeniaDestiny/research/kbm/PLAN_KBM.md): the mouse-and-keyboard input driver. Not part of upstream Xenia.
 *
 * Keys are read by physical position (KeyEvent::xdr_scancode, evdev codes) and mouse buttons from the window's input events, the
 * mouse movement from the window's relative mouse mode (Window::XdrSetRelativeMouse). Once per game frame (the guest's user-0
 * XamInputGetState, on the game loop thread) the driver
 *   - picks the active device: mouse and keyboard, or a pad (the last one used, InputSystem::XdrPadActivity);
 *   - with the look patch applied (patches/game/kbm_look.json) and the mouse active, writes the frame's yaw / pitch delta into the
 *     patch's data words and switches on the patch's gates: the game's look update then takes the mouse delta instead of the
 *     stick's rate * dt, which also drops reticle friction and adhesion; bullet bending and the red reticle stay (PLAN_KBM D1);
 *   - tells gameplay from menus by the patch's per-frame counter (it moves only while the look update runs);
 *   - returns the keys and buttons as a pad state, which InputSystem merges with the real pads.
 */

#ifndef XENIA_HID_XDR_KBM_XDR_KBM_INPUT_DRIVER_H_
#define XENIA_HID_XDR_KBM_XDR_KBM_INPUT_DRIVER_H_

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

#include "xenia/hid/input_driver.h"
#include "xenia/ui/window_listener.h"

namespace xe {
namespace hid {
namespace xdr_kbm {

// Game actions a key or mouse button can be bound to.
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
  kCaptureToggle,
  kActionCount
};

// Input codes: 1-255 = evdev key codes; 256+ = mouse buttons and the wheel.
constexpr uint16_t kCodeMouse1 = 256;  // left
constexpr uint16_t kCodeMouse2 = 257;  // right
constexpr uint16_t kCodeMouse3 = 258;  // middle
constexpr uint16_t kCodeMouse4 = 259;  // side, back
constexpr uint16_t kCodeMouse5 = 260;  // side, forward
constexpr uint16_t kCodeWheelUp = 261;
constexpr uint16_t kCodeWheelDown = 262;
constexpr uint16_t kCodeCount = 264;

class XdrKbmInputDriver final : public InputDriver {
 public:
  XdrKbmInputDriver(xe::ui::Window* window, size_t window_z_order);
  ~XdrKbmInputDriver() override;

  X_STATUS Setup() override;
  X_RESULT GetCapabilities(uint32_t user_index, uint32_t flags, X_INPUT_CAPABILITIES* out_caps) override;
  X_RESULT GetState(uint32_t user_index, X_INPUT_STATE* out_state) override;
  X_RESULT SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration) override;
  X_RESULT GetKeystroke(uint32_t user_index, uint32_t flags, X_INPUT_KEYSTROKE* out_keystroke) override;
  bool XdrIsKbm() const override { return true; }

  // State shared with the UI thread and the deferred UI calls (they hold it by shared_ptr, so a late call after the driver is gone
  // finds `alive` false).
  struct Shared;

 private:
  class InputListener : public xe::ui::WindowInputListener, public xe::ui::WindowListener {
   public:
    explicit InputListener(XdrKbmInputDriver& driver) : driver_(driver) {}
    void OnKeyDown(xe::ui::KeyEvent& e) override;
    void OnKeyUp(xe::ui::KeyEvent& e) override;
    void OnMouseDown(xe::ui::MouseEvent& e) override;
    void OnMouseUp(xe::ui::MouseEvent& e) override;
    void OnMouseWheel(xe::ui::MouseEvent& e) override;
    void OnLostFocus(xe::ui::UISetupEvent& e) override;

   private:
    XdrKbmInputDriver& driver_;
  };

  void LoadBindings();
  void SetCapture(bool on);          // UI thread
  void RequestCapture(bool on);      // any thread (deferred to the UI thread)
  void ScriptThread(std::string path);
  bool Bound(Action action) const;   // any key / button bound to it is down
  void Frame(X_INPUT_GAMEPAD& pad);  // game thread, once per user-0 read

  std::shared_ptr<Shared> shared_;
  InputListener listener_;
  bool listening_ = false;
  std::array<std::array<uint16_t, 4>, kActionCount> bindings_ = {};

  // Game-thread state (Frame).
  uint64_t frame_ = 0;
  bool active_ = true;           // InputDriver::is_active (no system UI) or test mode
  uint64_t last_pad_activity_ = 0;
  uint64_t pad_frame_ = 0;      // the last frame a pad was used
  uint64_t kbm_frame_ = 0;      // the last frame the mouse / keyboard was used
  uint64_t seen_kbm_input_ = 0;
  bool mouse_mode_ = false;
  uint64_t mode_told_frame_ = 0;
  int patch_state_ = 0;         // 0 unknown, 1 applied, -1 not applied
  uint32_t last_a_count_ = 0;
  int still_frames_ = 0;        // frames without the look update
  bool diag_ = false;           // XDR_KBM_DIAG: a log line per frame (research/kbm/drift_probe.py)
  bool in_control_ = true;      // the look update runs (gameplay); false = menus / cutscenes
  bool recapture_after_chat_ = false;
  int tap_y_ = 0, tap_lb_ = 0, tap_rb_ = 0;
  int heavy_hold_ = 0;
  bool prev_switch_ = false, prev_heavy_ = false;
  float menu_x_ = 0.0f, menu_y_ = 0.0f;
  bool cursor_patch_ = false;         // kbm_menu_cursor applied (checked with the look patch)
  uint32_t last_cursor_count_ = 0;
  int cursor_still_frames_ = 1000;    // frames since the cursor's update last ran
  uint32_t cursor_obj_ = 0;           // the cursor the mouse owns (0 = none)
  uint32_t packet_ = 0;
  uint64_t stats_frame_ = 0;
  double stats_counts_ = 0.0;

  std::thread script_thread_;
};

}  // namespace xdr_kbm
}  // namespace hid
}  // namespace xe

#endif  // XENIA_HID_XDR_KBM_XDR_KBM_INPUT_DRIVER_H_
