/**
 * XeniaDestiny (CHAT-C, research/chat/PLAN_CHAT.md CH-3 / CH-4): the chat box. A second ImGuiDialog in the drawer of the notice
 * overlay, bottom left above the weapons block. Closed: new lines show for --xdr_chat_fade_s and fade; the dialog is passive (no
 * input, no focus) and detaches when nothing is visible. Open (Enter): the scrollback and an input line; the dialog takes the
 * keyboard, the emulator hotkeys are skipped and the keyboard-to-pad driver (winkey) reads a neutral pad.
 * Created only when xdr_chat::Enabled() (XDR_NOTICE set and --xdr_chat).
 */
#ifndef XENIA_APP_XDR_CHAT_OVERLAY_H_
#define XENIA_APP_XDR_CHAT_OVERLAY_H_

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "xenia/ui/windowed_app_context.h"
#include "xenia/xdr_chat.h"

namespace xe {
namespace ui {
class ImGuiDrawer;
class KeyEvent;
class Window;
}  // namespace ui

namespace app {

class ChatDialog;
class ChatScript;

class ChatOverlay {
 public:
  ChatOverlay(ui::ImGuiDrawer* drawer, ui::WindowedAppContext& app_context, ui::Window* window);
  ~ChatOverlay();

  // UI thread, from EmulatorWindow::OnKeyDown (the top input listener). True when the key belongs to the chat: the emulator
  // hotkeys must not run. Enter opens the box (handled); while the box is open Esc closes it, Tab / Shift+Tab change the channel,
  // PgUp / PgDn scroll (handled); other keys go on to the ImGui drawer, which marks them handled.
  bool OnWindowKeyDown(ui::KeyEvent& e);
  // UI thread: a key went up (the Enter that opened or sent the box is released: its auto-repeat is no longer swallowed).
  void OnWindowKeyUp(ui::KeyEvent& e);
  // XeniaDestiny (CMD-2): UI thread, a typed character (before the ImGui drawer). '/' while the box is closed opens it with "/"
  // typed (layouts where '/' is a shifted key); the '/' of the key that just opened the box is swallowed (no "//"). True: handled.
  bool OnWindowKeyChar(ui::KeyEvent& e);
  // UI thread: the window lost the focus: the box closes, the draft stays.
  void OnFocusLost();
  bool capturing() const { return open_; }

  // UI thread: attaches the dialog when a line is to be shown or the box is open.
  void Sync();
  void DialogClosed(ChatDialog* dialog);

  // The test hook (xdr_chat_overlay.cc, XDR_CHAT_SCRIPT / --xdr_chat_script): one step on the UI thread.
  void RunScriptStep(const std::string& action, const std::string& arg);

 private:
  friend class ChatDialog;

  struct Guard {
    std::mutex mu;
    ChatOverlay* overlay = nullptr;
  };

  void Open();
  void Close();
  void OpenWithSlash();          // XeniaDestiny (CMD-2): opens the box with "/" typed, the cursor after it
  bool PickerKeyDown(ui::KeyEvent& e);  // XeniaDestiny (CMD-2): the title picker's keys (Up / Down / Enter / Esc)
  void SetCapture(bool on);
  void InjectKey(int vk, uint32_t key_char, bool shift, bool ctrl);

  ui::ImGuiDrawer* drawer_;
  ui::Window* window_;
  std::shared_ptr<Guard> guard_;
  ChatDialog* dialog_ = nullptr;
  std::unique_ptr<ChatScript> script_;

  // the box (UI thread only)
  bool open_ = false;
  bool enter_down_ = false;         // Enter is down (no key-up since its key-down): its auto-repeat is swallowed
  bool focus_input_ = false;        // the next frame gives the input line the keyboard focus
  bool scroll_to_end_ = false;      // the next frame scrolls the scrollback to the newest line
  int scroll_pages_ = 0;            // PgUp (-1) / PgDn (+1) presses not applied yet
  xdr_chat::Channel channel_ = xdr_chat::Channel::kInstance;
  char input_[1024] = {};           // 200 code points of UTF-8 fit
  std::vector<std::string> sent_;   // the last 20 lines sent (oldest first)
  int recall_ = -1;                 // -1: not recalling; else the index into sent_
  std::string recall_draft_;        // what was typed before Up started recalling
  uint64_t seen_serial_ = 0;
  // XeniaDestiny (CMD-2)
  bool slash_char_pending_ = false;  // the key-down of '/' opened the box: its character event is swallowed
  bool cursor_to_end_ = false;       // the next frame puts the input cursor after the prefilled text
  bool picker_open_ = false;         // the title picker replaces the scrollback and the input line
  int picker_sel_ = 0;               // index into the pickable entries: the earned titles, then None
};

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_XDR_CHAT_OVERLAY_H_
