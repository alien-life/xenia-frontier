/**
 * XeniaDestiny (KBM): the mouse-and-keyboard settings page, see xdr_kbm_settings.h.
 */

#include "xenia/app/xdr_kbm_settings.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <string>

#include "third_party/imgui/imgui.h"
#include "xenia/base/filesystem.h"
#include "xenia/hid/input_system.h"
#include "xenia/hid/xdr_kbm/xdr_kbm_settings.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"

namespace xe {
namespace app {

namespace kbm = xe::hid::xdr_kbm;

namespace {

constexpr float kPi = 3.14159265358979f;

// The window's size against the game's 720p (quarter steps above it, so a render preset always gets the same sizes).
float UiScale(const ImGuiIO& io) {
  const float s = io.DisplaySize.y / 720.0f;
  return std::min(2.5f, std::max(1.0f, std::round(s * 4.0f) / 4.0f));
}

// A gear: eight teeth around a ring with a hole.
void DrawGear(ImDrawList* dl, ImVec2 c, float r, ImU32 col, ImU32 hole) {
  const float tooth_w = r * 0.42f;
  for (int i = 0; i < 8; ++i) {
    const float a = i * (kPi / 4.0f);
    const float ca = std::cos(a), sa = std::sin(a);
    const float px = -sa, py = ca;  // perpendicular
    const float r0 = r * 0.62f, r1 = r;
    const float hw = tooth_w * 0.5f;
    dl->AddQuadFilled(ImVec2(c.x + ca * r0 - px * hw, c.y + sa * r0 - py * hw), ImVec2(c.x + ca * r1 - px * hw * 0.8f, c.y + sa * r1 - py * hw * 0.8f),
                      ImVec2(c.x + ca * r1 + px * hw * 0.8f, c.y + sa * r1 + py * hw * 0.8f), ImVec2(c.x + ca * r0 + px * hw, c.y + sa * r0 + py * hw),
                      col);
  }
  dl->AddCircleFilled(c, r * 0.72f, col, 32);
  dl->AddCircleFilled(c, r * 0.30f, hole, 24);
}

// The page's colours: neutral greys like the game's own menus (Xenia's default theme is green). Pushed around the page only.
constexpr int kStyleColors = 20;
void PushPageStyle() {
  auto c = [](float v, float a = 1.0f) { return ImVec4(v, v, v * 1.04f, a); };
  ImGui::PushStyleColor(ImGuiCol_WindowBg, c(0.07f, 0.94f));
  ImGui::PushStyleColor(ImGuiCol_TitleBg, c(0.11f));
  ImGui::PushStyleColor(ImGuiCol_TitleBgActive, c(0.15f));
  ImGui::PushStyleColor(ImGuiCol_Border, c(0.30f, 0.6f));
  ImGui::PushStyleColor(ImGuiCol_Button, c(0.19f));
  ImGui::PushStyleColor(ImGuiCol_ButtonHovered, c(0.30f));
  ImGui::PushStyleColor(ImGuiCol_ButtonActive, c(0.40f));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, c(0.16f));
  ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, c(0.22f));
  ImGui::PushStyleColor(ImGuiCol_FrameBgActive, c(0.28f));
  ImGui::PushStyleColor(ImGuiCol_SliderGrab, c(0.70f));
  ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, c(0.90f));
  ImGui::PushStyleColor(ImGuiCol_CheckMark, c(0.92f));
  ImGui::PushStyleColor(ImGuiCol_TableHeaderBg, c(0.13f));
  ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, c(1.0f, 0.03f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, c(0.05f, 0.6f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, c(0.32f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, c(0.42f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, c(0.52f));
  ImGui::PushStyleColor(ImGuiCol_Separator, c(0.30f));
}

// A section heading (ImGui 1.89 has no SeparatorText).
void Heading(const char* text) {
  ImGui::Spacing();
  ImGui::TextUnformatted(text);
  ImGui::Separator();
}

}  // namespace

class KbmSettingsDialog final : public ui::ImGuiDialog {
 public:
  KbmSettingsDialog(ui::ImGuiDrawer* drawer, KbmSettingsOverlay* overlay) : ui::ImGuiDialog(drawer), overlay_(overlay) {}
  ~KbmSettingsDialog() { kbm::SetUiWantsMouse(false); }

 protected:
  void OnClose() override {
    kbm::SetUiWantsMouse(false);
    overlay_->DialogClosed(this);
  }
  void OnDraw(ImGuiIO& io) override;

 private:
  void DrawGearButton(ImGuiIO& io, float s);
  void DrawPage(ImGuiIO& io, float s);

  KbmSettingsOverlay* overlay_;
  kbm::Settings edit_;  // the page's copy (sliders edit it; re-read whenever nothing is being dragged)
};

void KbmSettingsDialog::OnDraw(ImGuiIO& io) {
  const bool open = overlay_->page_open();
  // The gear only while the mouse is free; nothing at all (detached) while it is captured and the page is closed.
  if (!open && (kbm::MouseCaptured() || !kbm::DriverActive())) {
    Close();
    return;
  }
  const float s = UiScale(io);
  DrawGearButton(io, s);
  if (overlay_->page_open()) {
    DrawPage(io, s);
  }
  // A click on the gear or the page must not capture the mouse for the game (hid/xdr_kbm OnMouseDown).
  kbm::SetUiWantsMouse(io.WantCaptureMouse);
}

void KbmSettingsDialog::DrawGearButton(ImGuiIO& io, float s) {
  const float size = 26.0f * s;
  const float margin = 10.0f * s;
  ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - margin, margin), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
  ImGui::SetNextWindowBgAlpha(0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoBringToFrontOnFocus;
  if (ImGui::Begin("##xdr_kbm_gear", nullptr, flags)) {
    ImGui::InvisibleButton("gear", ImVec2(size, size));
    const bool hovered = ImGui::IsItemHovered();
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
      overlay_->SetPageOpen(!overlay_->page_open());
    }
    const ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
    const ImVec2 c((mn.x + mx.x) * 0.5f, (mn.y + mx.y) * 0.5f);
    const int alpha = hovered || overlay_->page_open() ? 235 : 110;
    DrawGear(ImGui::GetWindowDrawList(), c, size * 0.5f, IM_COL32(235, 235, 235, alpha), IM_COL32(20, 20, 20, alpha));
    if (hovered) {
      ImGui::SetTooltip("Mouse and keyboard settings");
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
}

void KbmSettingsDialog::DrawPage(ImGuiIO& io, float s) {
  if (!ImGui::IsAnyItemActive()) {
    edit_ = kbm::GetSettings();  // the keys bound meanwhile (the driver takes the pressed key) and any other change
  }
  ImGui::SetNextWindowSize(ImVec2(600.0f * s, 640.0f * s), ImGuiCond_Appearing);
  ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
  bool keep = true;
  PushPageStyle();
  if (!ImGui::Begin("Mouse and keyboard###xdr_kbm_settings", &keep, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
    ImGui::End();
    ImGui::PopStyleColor(kStyleColors);
    if (!keep) overlay_->SetPageOpen(false);
    return;
  }
  ImGui::SetWindowFontScale(s);

  // ---- the mouse ----
  Heading("Mouse");
  ImGui::PushItemWidth(-220.0f * s);
  float sens = float(edit_.sens);
  if (ImGui::SliderFloat("Sensitivity", &sens, 0.005f, 0.2f, "%.3f deg / count", ImGuiSliderFlags_Logarithmic)) {
    edit_.sens = sens;
    kbm::ApplySettings(edit_);
  }
  if (ImGui::IsItemDeactivatedAfterEdit()) kbm::SetSettings(edit_);
  ImGui::TextDisabled("  %.1f cm per 360 at 800 DPI  (%.1f in)", 360.0 / edit_.sens / 800.0 * 2.54, 360.0 / edit_.sens / 800.0);
  float ads = float(edit_.ads_mult);
  if (ImGui::SliderFloat("Zoomed-in multiplier", &ads, 0.25f, 2.0f, "x %.2f")) {
    edit_.ads_mult = ads;
    kbm::ApplySettings(edit_);
  }
  if (ImGui::IsItemDeactivatedAfterEdit()) kbm::SetSettings(edit_);
  float gain = float(edit_.menu_gain);
  if (ImGui::SliderFloat("Menu cursor speed", &gain, 0.25f, 4.0f, "x %.2f")) {
    edit_.menu_gain = gain;
    kbm::ApplySettings(edit_);
  }
  if (ImGui::IsItemDeactivatedAfterEdit()) kbm::SetSettings(edit_);
  if (ImGui::Checkbox("Invert vertical look", &edit_.invert_y)) {
    kbm::SetSettings(edit_);
  }
  ImGui::PopItemWidth();

  // ---- the keys ----
  Heading("Keys");
  int pending_action = -1, pending_slot = -1;
  const bool pending = kbm::RebindPending(&pending_action, &pending_slot);
  if (pending) {
    ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.35f, 1.0f), "Press a key, a mouse button or the wheel for \"%s\"   (Esc: cancel, Backspace: clear)",
                       kbm::ActionLabel(pending_action));
  } else {
    ImGui::TextDisabled("Click a key to change it; right-click clears it. Menus: Q / E switch tabs; X / Y / B as on screen.");
  }
  const float footer = ImGui::GetFrameHeightWithSpacing() * 2.6f;
  const ImGuiTableFlags tflags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
                                 ImGuiTableFlags_SizingStretchProp;
  if (ImGui::BeginTable("##keys", 1 + int(kbm::kMaxBind), tflags, ImVec2(0.0f, -footer))) {
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 2.4f);
    for (size_t slot = 0; slot < kbm::kMaxBind; ++slot) {
      ImGui::TableSetupColumn(slot == 0 ? "Key" : slot == 1 ? "Also" : "", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    }
    ImGui::TableHeadersRow();
    for (int a = 0; a < int(kbm::kActionCount); ++a) {
      ImGui::TableNextRow();
      ImGui::TableSetColumnIndex(0);
      ImGui::AlignTextToFramePadding();
      ImGui::TextUnformatted(kbm::ActionLabel(a));
      for (size_t slot = 0; slot < kbm::kMaxBind; ++slot) {
        ImGui::TableSetColumnIndex(int(slot) + 1);
        ImGui::PushID(a * 16 + int(slot));
        const bool waiting = pending && pending_action == a && pending_slot == int(slot);
        std::string label = waiting ? "..." : kbm::KeyLabel(edit_.bindings[a][slot]);
        if (label.empty()) label = "-";
        if (waiting) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.55f, 0.15f, 1.0f));
        if (ImGui::Button(label.c_str(), ImVec2(-FLT_MIN, 0.0f))) {
          kbm::BeginRebind(a, int(slot));  // the driver takes the next key / button / wheel detent
        }
        if (waiting) ImGui::PopStyleColor();
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right) && edit_.bindings[a][slot]) {
          edit_.bindings[a][slot] = 0;
          kbm::SetSettings(edit_);
        }
        ImGui::PopID();
      }
    }
    ImGui::EndTable();
  }

  // ---- footer ----
  if (ImGui::Button("Reset to defaults")) {
    kbm::CancelRebind();
    edit_ = kbm::DefaultSettings();
    kbm::SetSettings(edit_);
  }
  ImGui::SameLine();
  if (ImGui::Button("Close")) {
    keep = false;
  }
  ImGui::TextDisabled("Saved to %s.  Click into the game to capture the mouse; F9 releases it.",
                      xe::path_to_utf8(kbm::SettingsPath()).c_str());
  ImGui::End();
  ImGui::PopStyleColor(kStyleColors);
  if (!keep) {
    overlay_->SetPageOpen(false);
  }
}

KbmSettingsOverlay::KbmSettingsOverlay(ui::ImGuiDrawer* drawer, ui::WindowedAppContext& app_context)
    : drawer_(drawer), guard_(std::make_shared<Guard>()) {
  guard_->overlay = this;
  std::shared_ptr<Guard> guard = guard_;
  ui::WindowedAppContext* ctx = &app_context;
  // Any thread (the driver's Setup runs on the emulator thread): the gear follows the capture state on the UI thread.
  kbm::SetCaptureListener([guard, ctx](bool) {
    ctx->CallInUIThreadDeferred([guard]() {
      std::lock_guard<std::mutex> lock(guard->mu);
      if (guard->overlay) guard->overlay->Sync();
    });
  });
  kbm::SetPageRequestHandler([guard, ctx](bool open) {
    ctx->CallInUIThreadDeferred([guard, open]() {
      std::lock_guard<std::mutex> lock(guard->mu);
      if (guard->overlay) {
        guard->overlay->SetPageOpen(open);
        guard->overlay->Sync();
      }
    });
  });
}

KbmSettingsOverlay::~KbmSettingsOverlay() {
  kbm::SetCaptureListener(nullptr);
  kbm::SetPageRequestHandler(nullptr);
  {
    std::lock_guard<std::mutex> lock(guard_->mu);
    guard_->overlay = nullptr;
  }
  hid::XdrSetSettingsOpen(false);
  if (dialog_) {
    KbmSettingsDialog* d = dialog_;
    dialog_ = nullptr;
    delete d;  // its destructor removes it from the drawer
  }
}

void KbmSettingsOverlay::Sync() {
  if (dialog_) return;
  if (!kbm::DriverActive() || (kbm::MouseCaptured() && !page_open_)) return;
  dialog_ = new KbmSettingsDialog(drawer_, this);  // ImGuiDialog registers itself with the drawer
}

void KbmSettingsOverlay::DialogClosed(KbmSettingsDialog* dialog) {
  if (dialog_ == dialog) dialog_ = nullptr;
}

void KbmSettingsOverlay::SetPageOpen(bool open) {
  page_open_ = open;
  // Open: the keys stay out of the game (as with the chat box) and the mouse stays free.
  hid::XdrSetSettingsOpen(open);
  if (!open) kbm::CancelRebind();
}

}  // namespace app
}  // namespace xe
