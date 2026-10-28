/**
 * XeniaDestiny (KBM): the mouse-and-keyboard settings page. A small gear at the top right of the window while the mouse is free
 * (before the first click into the game, after F9 releases it, while the chat is open); a click on it opens the page: the mouse
 * settings (sensitivity, zoomed-in multiplier, menu cursor speed, invert) and every action's keys, rebound by clicking a key and
 * pressing the new one. Changes apply at once and are saved to <storage root>/xdr_kbm.txt (hid/xdr_kbm/xdr_kbm_settings.h).
 * Created only with --xdr_kbm. While the mouse is captured and the page is closed nothing is attached (nothing drawn, no cost).
 */
#ifndef XENIA_APP_XDR_KBM_SETTINGS_H_
#define XENIA_APP_XDR_KBM_SETTINGS_H_

#include <memory>
#include <mutex>

#include "xenia/ui/windowed_app_context.h"

namespace xe {
namespace ui {
class ImGuiDrawer;
}  // namespace ui

namespace app {

class KbmSettingsDialog;

class KbmSettingsOverlay {
 public:
  KbmSettingsOverlay(ui::ImGuiDrawer* drawer, ui::WindowedAppContext& app_context);
  ~KbmSettingsOverlay();

  // UI thread: attaches the dialog while the gear or the page should show (the mouse free, or the page open).
  void Sync();
  void DialogClosed(KbmSettingsDialog* dialog);

  bool page_open() const { return page_open_; }
  void SetPageOpen(bool open);

 private:
  // Shared with the queued UI-thread calls, so that a call queued before the overlay died does nothing.
  struct Guard {
    std::mutex mu;
    KbmSettingsOverlay* overlay = nullptr;
  };

  ui::ImGuiDrawer* drawer_;
  std::shared_ptr<Guard> guard_;
  KbmSettingsDialog* dialog_ = nullptr;
  bool page_open_ = false;
};

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_XDR_KBM_SETTINGS_H_
