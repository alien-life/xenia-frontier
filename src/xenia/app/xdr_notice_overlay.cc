/**
 * XeniaDestiny: notice overlay (see xdr_notice_overlay.h). All drawing happens on the UI thread inside the ImGui
 * drawer's frame; the notice, the markers and the prompt are read under the xdr_notice mutex.
 *
 * PT5-E1b: three things share the dialog. (1) The notice band (unchanged). (2) Markers: the server's beacons, drawn
 * world-anchored once the camera is valid (xdr_notice::ReadCameraState, CAMERA.md's model; until then a
 * list at the top right with each beacon's distance from the player). (3) The hold prompt: "HOLD [X]" in the lower middle;
 * the local pad's X (hid::XdrLastPadUser0, the game's own XamInputGetState read) held for hold_ms sends prompt_done once per
 * prompt id. The dialog is attached while any of the three is on screen (the drawer repaints only then).
 */
#include "xenia/app/xdr_notice_overlay.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/imgui/imgui.h"
#include "xenia/base/logging.h"
#include "xenia/hid/input_system.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/xdr_notice.h"
#include "xenia/xdr_notice_player.h"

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

// PT5-E1b
constexpr uint16_t kPadX = 0x4000;       // X_INPUT_GAMEPAD_X (xenia/hid/input.h)
constexpr double kPadStaleS = 0.5;       // X counts as held only while the game keeps reading the pad (its reads come every frame)
constexpr double kConfirmFlashS = 0.9;   // the "CONFIRMED" flash after a completed hold
constexpr float kPromptTitlePx = 22.0f;  // the prompt's own sizes at 720 lines
constexpr float kPromptSubPx = 16.0f;
constexpr float kBeaconPx = 15.0f;       // marker label size at 720 lines
constexpr float kBeaconSubPx = 12.0f;
constexpr double kBeaconFarM = 350.0;     // hidden beyond this distance (from the eye)
constexpr double kBeaconFadeM = 300.0;    // faded in from here to kBeaconFarM
constexpr double kPromptRadiusM = 8.0;    // within this of the player, a beacon drops to half alpha while a prompt is up

ImFont* AtlasFont(ImGuiIO& io, int index) {
  return io.Fonts->Fonts.Size > index ? io.Fonts->Fonts[index] : io.Fonts->Fonts[0];
}

std::string Upper(const std::string& s) {
  std::string out = s;
  for (char& c : out) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  return out;
}

// XeniaDestiny (CHAT-C): the length of the UTF-8 sequence at text[i] (1 for a stray byte). Since the client decodes \uXXXX (C-5),
// a notice may carry multi-byte characters; the letter spacing steps by character, not by byte.
size_t GlyphLen(const std::string& text, size_t i) {
  const unsigned char c = static_cast<unsigned char>(text[i]);
  const size_t n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
  return std::min(n, text.size() - i);
}

// Letter-spaced text: each glyph is placed on its own so the spacing is exact.
float SpacedWidth(ImFont* font, float px, float spacing_em, const std::string& text) {
  float w = 0.0f;
  for (size_t i = 0; i < text.size();) {
    const size_t n = GlyphLen(text, i);
    w += font->CalcTextSizeA(px, FLT_MAX, 0.0f, &text[i], &text[i] + n).x;
    i += n;
    if (i < text.size()) w += spacing_em * px;
  }
  return w;
}

void DrawSpacedCentred(ImDrawList* dl, ImFont* font, float px, float spacing_em, float centre_x, float y, const std::string& text,
                       ImU32 col) {
  float x = centre_x - SpacedWidth(font, px, spacing_em, text) * 0.5f;
  for (size_t i = 0; i < text.size();) {
    const size_t n = GlyphLen(text, i);
    dl->AddText(font, px, ImVec2(x, y), col, &text[i], &text[i] + n);
    x += font->CalcTextSizeA(px, FLT_MAX, 0.0f, &text[i], &text[i] + n).x + spacing_em * px;
    i += n;
  }
}

void DrawSpacedAt(ImDrawList* dl, ImFont* font, float px, float spacing_em, float x, float y, const std::string& text, ImU32 col) {
  for (size_t i = 0; i < text.size();) {
    const size_t n = GlyphLen(text, i);
    dl->AddText(font, px, ImVec2(x, y), col, &text[i], &text[i] + n);
    x += font->CalcTextSizeA(px, FLT_MAX, 0.0f, &text[i], &text[i] + n).x + spacing_em * px;
    i += n;
  }
}

// The window-height scale of the notice (the render presets: 1080p 1.5, 1440p 2.0; clamped 0.6..3.0).
float UiScale(const ImGuiIO& io) {
  const float s_raw = io.DisplaySize.y / 720.0f;
  return std::min(3.0f, std::max(0.6f, s_raw > 1.0f ? std::round(s_raw * 4.0f) / 4.0f : s_raw));
}

std::string JsonEsc(const std::string& s) {
  std::string out;
  for (char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (static_cast<unsigned char>(c) < 0x20) {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

// ---- the camera (PT5-E1a's model, research/playtest/pt5_e1a/CAMERA.md) -----------------------------------------------------------
// r = f x u; the sign of the right vector is one constant (E1a confirms the handedness: flip kCamRightSign if beacons mirror).
constexpr double kCamRightSign = 1.0;
constexpr double kCamAspect = 16.0 / 9.0;  // the game frame; ndc_y is scaled by it (the model of CAMERA.md)

// Projects a world point to the window (pixels). false: behind the camera (z <= 0.1), or off the frame.
bool WorldToScreen(const xdr_notice::CameraState& cam, const double p[3], float w, float h, ImVec2* out) {
  if (!cam.ok) return false;
  const double d[3] = {p[0] - cam.eye[0], p[1] - cam.eye[1], p[2] - cam.eye[2]};
  const double r[3] = {kCamRightSign * (cam.fwd[1] * cam.up[2] - cam.fwd[2] * cam.up[1]),
                       kCamRightSign * (cam.fwd[2] * cam.up[0] - cam.fwd[0] * cam.up[2]),
                       kCamRightSign * (cam.fwd[0] * cam.up[1] - cam.fwd[1] * cam.up[0])};
  const double z = d[0] * cam.fwd[0] + d[1] * cam.fwd[1] + d[2] * cam.fwd[2];
  if (!(z > 0.1)) return false;
  const double x = d[0] * r[0] + d[1] * r[1] + d[2] * r[2];
  const double y = d[0] * cam.up[0] + d[1] * cam.up[1] + d[2] * cam.up[2];
  const double t = std::tan(cam.hfov * 0.5);
  if (!(t > 1e-6)) return false;
  const double ndc_x = (x / z) / t;
  const double ndc_y = kCamAspect * (y / z) / t;
  if (std::fabs(ndc_x) > 1.2 || std::fabs(ndc_y) > 1.2) return false;
  const double u = 0.5 + 0.5 * ndc_x, v = 0.5 - 0.5 * ndc_y;
  out->x = static_cast<float>(u * w);
  out->y = static_cast<float>(v * h);
  return true;
}

double Distance3(const double a[3], const double b[3]) {
  const double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
  return std::sqrt(dx * dx + dy * dy + dz * dz);
}

double Distance3(const double a[3], const xdr_notice::Vec3& b) {
  const double bb[3] = {b.x, b.y, b.z};
  return Distance3(a, bb);
}

// A diamond (the beacon's icon), filled.
void DrawDiamond(ImDrawList* dl, ImVec2 c, float r, ImU32 col) {
  dl->AddQuadFilled(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y), col);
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
  bool DrawNotice(ImGuiIO& io, double now);
  bool DrawMarkers(ImGuiIO& io, double now);
  bool DrawPrompt(ImGuiIO& io, double now);

  NoticeOverlay* overlay_;
  // PT5-E1b: the hold (UI thread only)
  double last_frame_ = -1;
  uint64_t pad_seq_ = 0;
  double pad_seq_changed_at_ = -1;
  std::string hold_id_;             // the prompt the hold accumulates for
  double hold_ms_acc_ = 0;
  bool has_confirmed_ = false;
  std::string confirmed_id_;        // X is ignored for this id until a prompt with another id arrives
  double confirm_flash_at_ = -1;
};

void NoticeDialog::OnDraw(ImGuiIO& io) {
  const double now = xdr_notice::Now();
  bool any = DrawNotice(io, now);
  any = DrawMarkers(io, now) || any;
  any = DrawPrompt(io, now) || any;
  if (!any) Close();
}

bool NoticeDialog::DrawNotice(ImGuiIO& io, double now) {
  xdr_notice::Notice n;
  if (!xdr_notice::Snapshot(&n)) return false;
  const double age = now - n.shown_at;
  float alpha = static_cast<float>(std::min(1.0, std::max(0.0, age / kFadeIn)));
  if (n.cancelled_at >= 0) {
    const double since = now - n.cancelled_at;
    if (since >= kFadeOut) return false;
    alpha = std::min(alpha, static_cast<float>(1.0 - since / kFadeOut));
  } else if (n.ttl_s > 0) {
    const double left = n.ttl_s - age;
    if (left <= 0) return false;
    alpha = std::min(alpha, static_cast<float>(std::min(1.0, left / kFadeOut)));
  }
  if (alpha <= 0.0f) return false;

  const float w = io.DisplaySize.x;
  const float h = io.DisplaySize.y;
  // XeniaDestiny (render presets): up to 3.0 (2160p); above 720 in quarter
  // steps so a preset always gets the same font sizes (1080p 1.5, 1440p 2.0).
  const float s = UiScale(io);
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
  return true;
}

bool NoticeDialog::DrawMarkers(ImGuiIO& io, double now) {
  (void)now;
  std::vector<xdr_notice::Marker> items;
  if (!xdr_notice::SnapshotMarkers(&items)) return false;
  const float w = io.DisplaySize.x;
  const float h = io.DisplaySize.y;
  const float s = UiScale(io);
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  ImFont* title = AtlasFont(io, kFontTitle);
  ImFont* sub = AtlasFont(io, kFontSub);
  xdr_notice::CameraState cam;
  xdr_notice::ReadCameraState(&cam);  // every frame; the checks are inside (xdr_notice_player.cc)
  xdr_notice::Vec3 player;
  const bool have_player = xdr_notice::PlayerPositionNow(&player);
  const ImU32 col = IM_COL32(255, 255, 255, 235);
  const ImU32 dim = IM_COL32(210, 210, 210, 235);
  // PT5-E1b evidence: once per marker set (not per frame): the camera and where each beacon lands, on the window
  static std::string logged_set;
  {
    std::string key;
    for (const auto& mk : items) key += fmt::format("{}@{:.1f},{:.1f},{:.1f};", mk.id, mk.pos[0], mk.pos[1], mk.pos[2]);
    if (key != logged_set) {
      logged_set = key;
      if (cam.ok) {
        XELOGI("XDR: notice camera eye=({:.2f},{:.2f},{:.2f}) fwd=({:.4f},{:.4f},{:.4f}) up=({:.4f},{:.4f},{:.4f}) hfov_deg={:.2f} sign={:.0f}",
               cam.eye[0], cam.eye[1], cam.eye[2], cam.fwd[0], cam.fwd[1], cam.fwd[2], cam.up[0], cam.up[1], cam.up[2],
               cam.hfov * 180.0 / 3.14159265358979, kCamRightSign);
      } else {
        XELOGI("XDR: notice camera not valid: the list is drawn");
      }
      for (const auto& mk : items) {
        ImVec2 p(-1.0f, -1.0f);
        const bool on = cam.ok && WorldToScreen(cam, mk.pos, w, h, &p);
        XELOGI("XDR: notice beacon id={} pos=({:.2f},{:.2f},{:.2f}) on_screen={} px=({:.1f},{:.1f}) window={}x{}", mk.id, mk.pos[0],
               mk.pos[1], mk.pos[2], on ? "true" : "false", p.x, p.y, w, h);
      }
    }
  }
  if (cam.ok) {
    // PT5-E1b polish: a beam from the base up 8 m, the diamond at the base, the label above it. Hidden beyond 350 m and faded
    // 350 -> 300 m; at half alpha within 8 m of the player (so it does not fight the prompt). The sizes are fixed (no shrink
    // with distance), so far beacons stay readable.
    xdr_notice::Prompt prompt;
    const bool prompt_on = xdr_notice::SnapshotPrompt(&prompt);
    const float beam_w = 2.5f * s;
    for (const auto& mk : items) {
      const double dist = Distance3(mk.pos, cam.eye);
      if (dist > kBeaconFarM) continue;
      float fade = dist > kBeaconFadeM ? static_cast<float>((kBeaconFarM - dist) / (kBeaconFarM - kBeaconFadeM)) : 1.0f;
      if (prompt_on && have_player && Distance3(mk.pos, player) < kPromptRadiusM) fade *= 0.5f;
      ImVec2 base;
      if (!WorldToScreen(cam, mk.pos, w, h, &base)) continue;
      const double top_p[3] = {mk.pos[0], mk.pos[1], mk.pos[2] + 8.0};
      ImVec2 top;
      if (WorldToScreen(cam, top_p, w, h, &top)) {
        // the beam: transparent at the top, ~60 % at the base
        const ImU32 clear = IM_COL32(255, 255, 255, 0);
        const ImU32 bottom = IM_COL32(255, 255, 255, static_cast<int>(150 * fade));
        dl->AddRectFilledMultiColor(ImVec2(base.x - beam_w * 0.5f, top.y), ImVec2(base.x + beam_w * 0.5f, base.y), clear, clear, bottom,
                                    bottom);
      }
      const ImU32 fcol = IM_COL32(255, 255, 255, static_cast<int>(235 * fade));
      const ImU32 fdim = IM_COL32(210, 210, 210, static_cast<int>(235 * fade));
      DrawDiamond(dl, base, 9.0f * s, fcol);
      std::string line = Upper(mk.label);
      line += fmt::format("  {:.0f} M", dist);  // from the eye: the camera is the player's view
      const float px = kBeaconPx * s;
      const float tw = SpacedWidth(title, px, kTitleSpacing, line);
      DrawSpacedAt(dl, title, px, kTitleSpacing, base.x - tw * 0.5f, base.y - 26.0f * s, line, fcol);
      if (!mk.sub.empty()) {
        const float spx = kBeaconSubPx * s;
        const float sw = SpacedWidth(sub, spx, kSubSpacing, Upper(mk.sub));
        DrawSpacedAt(dl, sub, spx, kSubSpacing, base.x - sw * 0.5f, base.y + 12.0f * s, Upper(mk.sub), fdim);
      }
    }
    return true;
  }
  // no camera yet (PT5-E1a): the list at the top right, each beacon with its distance
  const float px = kBeaconPx * s;
  const float spx = kBeaconSubPx * s;
  const float row_h = px + spx + 10.0f * s;
  const float pad = 14.0f * s;
  float y = h * 0.05f;
  for (const auto& mk : items) {
    std::string label = Upper(mk.label);
    // the distance only when the player position is known (the server's where poll fills it in play)
    const std::string dist = have_player ? fmt::format("{:.0f} M", Distance3(mk.pos, player)) : std::string();
    const float lw = SpacedWidth(title, px, kTitleSpacing, label);
    const float dw = dist.empty() ? 0.0f : SpacedWidth(sub, px, kTitleSpacing, dist);
    const float block_w = 14.0f * s + lw + (dist.empty() ? 0.0f : 12.0f * s + dw);
    const float x0 = w - pad - block_w;
    dl->AddRectFilled(ImVec2(x0 - 8.0f * s, y - 4.0f * s), ImVec2(w - pad + 8.0f * s, y + row_h - 6.0f * s), IM_COL32(0, 0, 0, 110),
                      4.0f * s);
    DrawDiamond(dl, ImVec2(x0 + 6.0f * s, y + px * 0.55f), 5.0f * s, col);
    DrawSpacedAt(dl, title, px, kTitleSpacing, x0 + 14.0f * s, y, label, col);
    if (!dist.empty()) DrawSpacedAt(dl, sub, px, kTitleSpacing, x0 + 14.0f * s + lw + 12.0f * s, y, dist, dim);
    if (!mk.sub.empty()) {
      DrawSpacedAt(dl, sub, spx, kSubSpacing, x0 + 14.0f * s, y + px + 2.0f * s, Upper(mk.sub), dim);
    }
    y += row_h;
  }
  return true;
}

bool NoticeDialog::DrawPrompt(ImGuiIO& io, double now) {
  // the local pad: the X button of user 0 as the game read it, counted only while the reads keep coming
  const hid::XdrPadSample pad = hid::XdrLastPadUser0();
  if (pad.seq != pad_seq_) {
    pad_seq_ = pad.seq;
    pad_seq_changed_at_ = now;
  }
  const bool x_down = (pad.buttons & kPadX) != 0 && pad_seq_changed_at_ >= 0 && now - pad_seq_changed_at_ < kPadStaleS;
  const double dt = last_frame_ < 0 ? 0.0 : std::min(0.1, std::max(0.0, now - last_frame_));
  last_frame_ = now;

  xdr_notice::Prompt p;
  const bool visible = xdr_notice::SnapshotPrompt(&p);
  const bool flashing = confirm_flash_at_ >= 0 && now - confirm_flash_at_ < kConfirmFlashS;
  if (!visible) {
    hold_id_.clear();
    hold_ms_acc_ = 0;
    return false;  // a cleared prompt takes its confirm flash with it
  }
  if (p.id != hold_id_) {
    hold_id_ = p.id;
    hold_ms_acc_ = 0;
  }
  const bool holdable = p.enabled && !(has_confirmed_ && p.id == confirmed_id_);
  double progress = 0;
  if (holdable) {
    if (x_down) {
      hold_ms_acc_ += dt * 1000.0;
    } else {
      hold_ms_acc_ = 0;  // a release before the end resets the hold
    }
    progress = std::min(1.0, hold_ms_acc_ / p.hold_ms);
    if (progress >= 1.0) {
      const std::string line = fmt::format("{{\"event\":\"prompt_done\",\"id\":\"{}\"}}\n", JsonEsc(p.id));
      const bool sent = xdr_notice::SendLine(line);
      XELOGI("XDR: notice prompt_done id={} sent={}", p.id, sent ? "true" : "false");
      hold_ms_acc_ = 0;
      progress = 0;
      if (sent) {
        has_confirmed_ = true;
        confirmed_id_ = p.id;
        confirm_flash_at_ = now;
      }
    }
  }

  const float w = io.DisplaySize.x;
  const float h = io.DisplaySize.y;
  const float s = UiScale(io);
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  ImFont* title = AtlasFont(io, kFontTitle);
  ImFont* sub_font = AtlasFont(io, kFontSub);
  const float tpx = kPromptTitlePx * s;
  const float spx = kPromptSubPx * s;
  const float gap = 8.0f * s;
  const float y0 = h * 0.66f;
  const ImU32 white = IM_COL32(255, 255, 255, 245);
  const ImU32 grey = IM_COL32(180, 180, 180, 235);  // disabled: light grey, readable on the band
  const ImU32 text_col = p.enabled ? white : grey;
  {
    // a translucent band behind the prompt (like the notice band), so white text reads on bright sky
    const float pad_x = 18.0f * s, pad_y = 10.0f * s;
    const float title_w = SpacedWidth(title, tpx, kTitleSpacing, Upper(p.text));
    const float band_w = std::max(title_w, 260.0f * s) + 2.0f * pad_x;
    const float band_h = tpx + gap + spx + (p.enabled ? gap + 5.0f * s + gap : 0.0f) + 2.0f * pad_y;
    const float bx0 = w * 0.5f - band_w * 0.5f, by0 = y0 - pad_y;
    dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx0 + band_w, by0 + band_h), IM_COL32(0, 0, 0, 150), 6.0f * s);
  }
  if (!p.text.empty()) {
    DrawSpacedCentred(dl, title, tpx, kTitleSpacing, w * 0.5f, y0, Upper(p.text), text_col);
  }
  const float y1 = y0 + tpx + gap;
  if (flashing && confirm_flash_at_ >= 0 && p.id == confirmed_id_) {
    const int a = static_cast<int>(245.0 * (1.0 - (now - confirm_flash_at_) / kConfirmFlashS));
    DrawSpacedCentred(dl, sub_font, spx, kSubSpacing, w * 0.5f, y1, "CONFIRMED", IM_COL32(255, 255, 255, std::max(0, a)));
    return true;
  }
  // the sub line: "[X]" is drawn as a button glyph (a box with an X) when the prompt is enabled
  const std::string sub = Upper(p.sub);
  const size_t at = p.enabled ? sub.find("[X]") : std::string::npos;
  if (at == std::string::npos) {
    DrawSpacedCentred(dl, sub_font, spx, kSubSpacing, w * 0.5f, y1, sub, p.enabled ? IM_COL32(230, 230, 230, 245) : grey);
  } else {
    const std::string before = sub.substr(0, at), after = sub.substr(at + 3);
    const float box = 18.0f * s;
    const float bw = SpacedWidth(sub_font, spx, kSubSpacing, before);
    const float aw = SpacedWidth(sub_font, spx, kSubSpacing, after);
    const float total = bw + (before.empty() ? 0.0f : 6.0f * s) + box + (after.empty() ? 0.0f : 6.0f * s) + aw;
    float x = w * 0.5f - total * 0.5f;
    DrawSpacedAt(dl, sub_font, spx, kSubSpacing, x, y1, before, IM_COL32(230, 230, 230, 245));
    x += bw + (before.empty() ? 0.0f : 6.0f * s);
    const ImVec2 b0(x, y1 - 1.0f * s), b1(x + box, y1 + box - 1.0f * s);
    dl->AddRect(b0, b1, IM_COL32(255, 255, 255, 245), 4.0f * s, 0, 1.5f * s);
    const float xw = sub_font->CalcTextSizeA(spx, FLT_MAX, 0.0f, "X", nullptr).x;
    dl->AddText(sub_font, spx, ImVec2(x + (box - xw) * 0.5f, y1 - 1.0f * s), IM_COL32(255, 255, 255, 245), "X");
    x += box + (after.empty() ? 0.0f : 6.0f * s);
    DrawSpacedAt(dl, sub_font, spx, kSubSpacing, x, y1, after, IM_COL32(230, 230, 230, 245));
  }
  if (p.enabled) {
    // the hold: a bar that fills while X is held
    const float bar_w = 220.0f * s, bar_h = 5.0f * s;
    const float bx = w * 0.5f - bar_w * 0.5f, by = y1 + spx + gap;
    dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bar_w, by + bar_h), IM_COL32(0, 0, 0, 150));
    if (progress > 0) {
      dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + static_cast<float>(progress) * bar_w, by + bar_h), IM_COL32(255, 255, 255, 240));
    }
    dl->AddRect(ImVec2(bx, by), ImVec2(bx + bar_w, by + bar_h), IM_COL32(255, 255, 255, 170));
  }
  return true;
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
  std::vector<xdr_notice::Marker> markers;
  xdr_notice::Prompt prompt;
  // PT5-E1b: a notice, a marker set or a prompt on screen attaches the dialog (nothing else does)
  const bool any = xdr_notice::Snapshot(&n) || xdr_notice::SnapshotMarkers(&markers) || xdr_notice::SnapshotPrompt(&prompt);
  if (!any) return;
  dialog_ = new NoticeDialog(drawer_, this);  // ImGuiDialog registers itself with the drawer
}

void NoticeOverlay::DialogClosed(NoticeDialog* dialog) {
  if (dialog_ == dialog) dialog_ = nullptr;
}

}  // namespace app
}  // namespace xe
