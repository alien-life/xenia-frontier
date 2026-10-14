/**
 * XeniaDestiny: the notice overlay. Draws the notice of xdr_notice (the server's "show" / "cancel") on top of the
 * game with the ImGui drawer: a translucent band in the upper third, uppercase letter-spaced title, optional sub
 * line, the countdown digits large. It takes no input and no focus, and it is a dialog only while a notice is on
 * screen (the drawer repaints only while a dialog is attached). Created only when XDR_NOTICE is set.
 */
#ifndef XENIA_APP_XDR_NOTICE_OVERLAY_H_
#define XENIA_APP_XDR_NOTICE_OVERLAY_H_

#include <memory>
#include <mutex>

#include "xenia/ui/windowed_app_context.h"

namespace xe {
namespace ui {
class ImGuiDrawer;
}  // namespace ui

namespace app {

class NoticeDialog;

class NoticeOverlay {
 public:
  NoticeOverlay(ui::ImGuiDrawer* drawer, ui::WindowedAppContext& app_context);
  ~NoticeOverlay();

  // UI thread: attaches a dialog when a notice is on screen and none is attached.
  void Sync();
  // The dialog that is attached is gone (called by NoticeDialog when it closes).
  void DialogClosed(NoticeDialog* dialog);

 private:
  // Shared with the queued UI-thread calls, so that a call queued before the overlay died does nothing.
  struct Guard {
    std::mutex mu;
    NoticeOverlay* overlay = nullptr;
  };

  ui::ImGuiDrawer* drawer_;
  std::shared_ptr<Guard> guard_;
  NoticeDialog* dialog_ = nullptr;
};

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_XDR_NOTICE_OVERLAY_H_
