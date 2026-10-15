/**
 * XeniaDestiny: notice overlay (see xdr_notice_overlay.h). All drawing happens on the UI thread inside the ImGui
 * drawer's frame; the notice itself is read under the xdr_notice mutex.
 */
#include "xenia/app/xdr_notice_overlay.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <string>

#include "third_party/imgui/imgui.h"
#include "xenia/base/logging.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/xdr_notice.h"

namespace xe {
namespace app {
namespace {

constexpr double kFadeIn = 0.35;   // seconds
constexpr double kFadeOut = 0.45;  // seconds, the last part of a ttl or after a cancel
constexpr int kFontSub = 1;        // the atlas fonts AddFontsForXdrNotice adds (Fonts[0] stays the default UI font)
constexpr int kFontTitle = 2;
constexpr int kFontDigits = 3;

// Layout at 720 lines; scales with the window height (clamped).
constexpr float kTitlePx = 24.0f;
constexpr float kSubPx = 16.0f;
constexpr float kDigitPx = 64.0f;
constexpr float kTitleSpacing = 0.16f;  // letter spacing, in em
constexpr float kSubSpacing = 0.12f;
constexpr float kDigitSpacing = 0.05f;

ImFont* AtlasFont(ImGuiIO& io, int index) {
  return io.Fonts->Fonts.Size > index ? io.Fonts->Fonts[index] : io.Fonts->Fonts[0];
}

std::string Upper(const std::string& s) {
  std::string out = s;
  for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return out;
}

// Letter-spaced text: each glyph is placed on its own so the spacing is exact.
float SpacedWidth(ImFont* font, float px, float spacing_em, const std::string& text) {
  float w = 0.0f;
  for (size_t i = 0; i < text.size(); ++i) {
    w += font->CalcTextSizeA(px, FLT_MAX, 0.0f, &text[i], &text[i] + 1).x;
    if (i + 1 < text.size()) w += spacing_em * px;
  }
  return w;
}

void DrawSpacedCentred(ImDrawList* dl, ImFont* font, float px, float spacing_em, float centre_x, float y, const std::string& text,
                       ImU32 col) {
  float x = centre_x - SpacedWidth(font, px, spacing_em, text) * 0.5f;
  for (size_t i = 0; i < text.size(); ++i) {
    dl->AddText(font, px, ImVec2(x, y), col, &text[i], &text[i] + 1);
    x += font->CalcTextSizeA(px, FLT_MAX, 0.0f, &text[i], &text[i] + 1).x + spacing_em * px;
  }
}

}  // namespace

class NoticeDialog final : public ui::ImGuiDialog {
 public:
  NoticeDialog(ui::ImGuiDrawer* drawer, NoticeOverlay* overlay) : ui::ImGuiDialog(drawer), overlay_(overlay) {}

  // Draws, takes no input: the drawer does not listen to the window for it.
  bool IsPassiveOverlay() const override { return true; }

 protected:
  void OnClose() override { overlay_->DialogClosed(this); }
  void OnDraw(ImGuiIO& io) override;

 private:
  NoticeOverlay* overlay_;
};

void NoticeDialog::OnDraw(ImGuiIO& io) {
  xdr_notice::Notice n;
  if (!xdr_notice::Snapshot(&n)) {
    Close();
    return;
  }
  const double now = xdr_notice::Now();
  const double age = now - n.shown_at;
  float alpha = static_cast<float>(std::min(1.0, std::max(0.0, age / kFadeIn)));
  if (n.cancelled_at >= 0) {
    const double since = now - n.cancelled_at;
    if (since >= kFadeOut) {
      Close();
      return;
    }
    alpha = std::min(alpha, static_cast<float>(1.0 - since / kFadeOut));
  } else if (n.ttl_s > 0) {
    const double left = n.ttl_s - age;
    if (left <= 0) {
      Close();
      return;
    }
    alpha = std::min(alpha, static_cast<float>(std::min(1.0, left / kFadeOut)));
  }
  if (alpha <= 0.0f) return;

  const float w = io.DisplaySize.x;
  const float h = io.DisplaySize.y;
  // XeniaDestiny (render presets): up to 3.0 (2160p); above 720 in quarter
  // steps so a preset always gets the same font sizes (1080p 1.5, 1440p 2.0).
  const float s_raw = h / 720.0f;
  const float s = std::min(
      3.0f, std::max(0.6f, s_raw > 1.0f ? std::round(s_raw * 4.0f) / 4.0f
                                        : s_raw));
  const float pad = 14.0f * s;
  const float gap = 6.0f * s;
  const bool has_sub = !n.sub.empty();
  const bool has_digits = n.countdown_s >= 0.0;
  const float title_px = kTitlePx * s;
  const float sub_px = kSubPx * s;
  const float digit_px = kDigitPx * s;
  float band_h = pad * 2.0f + title_px;
  if (has_sub) band_h += gap + sub_px;
  if (has_digits) band_h += gap + digit_px;
  const float top = h * 0.20f;  // the upper third

  const int a = static_cast<int>(std::lround(alpha * 255.0f));
  const bool cancel_style = n.style == "cancel";
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  dl->AddRectFilled(ImVec2(0.0f, top), ImVec2(w, top + band_h), IM_COL32(0, 0, 0, a * 150 / 255));
  float y = top + pad;
  const ImU32 title_col = cancel_style ? IM_COL32(200, 200, 200, a) : IM_COL32(255, 255, 255, a);
  DrawSpacedCentred(dl, AtlasFont(io, kFontTitle), title_px, kTitleSpacing, w * 0.5f, y, Upper(n.title), title_col);
  y += title_px;
  if (has_sub) {
    y += gap;
    DrawSpacedCentred(dl, AtlasFont(io, kFontSub), sub_px, kSubSpacing, w * 0.5f, y, Upper(n.sub), IM_COL32(230, 230, 230, a));
    y += sub_px;
  }
  if (has_digits) {
    y += gap;
    const double left = std::max(0.0, n.countdown_s - age);
    const std::string digits = std::to_string(static_cast<int>(std::ceil(left)));
    DrawSpacedCentred(dl, AtlasFont(io, kFontDigits), digit_px, kDigitSpacing, w * 0.5f, y, digits, IM_COL32(255, 255, 255, a));
  }
}

NoticeOverlay::NoticeOverlay(ui::ImGuiDrawer* drawer, ui::WindowedAppContext& app_context)
    : drawer_(drawer), guard_(std::make_shared<Guard>()) {
  guard_->overlay = this;
  std::shared_ptr<Guard> guard = guard_;
  ui::WindowedAppContext* ctx = &app_context;
  xdr_notice::SetOnChange([guard, ctx]() {
    ctx->CallInUIThreadDeferred([guard]() {
      std::lock_guard<std::mutex> lock(guard->mu);
      if (guard->overlay) guard->overlay->Sync();
    });
  });
}

NoticeOverlay::~NoticeOverlay() {
  xdr_notice::SetOnChange(nullptr);
  {
    std::lock_guard<std::mutex> lock(guard_->mu);
    guard_->overlay = nullptr;
  }
  if (dialog_) {
    NoticeDialog* d = dialog_;
    dialog_ = nullptr;
    delete d;  // its destructor removes it from the drawer
  }
}

void NoticeOverlay::Sync() {
  if (dialog_) return;
  xdr_notice::Notice n;
  if (!xdr_notice::Snapshot(&n)) return;
  dialog_ = new NoticeDialog(drawer_, this);  // ImGuiDialog registers itself with the drawer
}

void NoticeOverlay::DialogClosed(NoticeDialog* dialog) {
  if (dialog_ == dialog) dialog_ = nullptr;
}

}  // namespace app
}  // namespace xe
