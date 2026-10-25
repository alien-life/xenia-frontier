/**
 * XeniaDestiny (CHAT-C): the chat box (see xdr_chat_overlay.h). Everything here runs on the UI thread, inside the ImGui drawer's
 * frame or in the window's key events; the lines and the channel state come from xdr_chat (its own mutex).
 *
 * User text is only ever drawn as text (ImDrawList::AddText / InputText with begin / end pointers), never as a format string.
 *
 * Test hook (inert unless set): --xdr_chat_script=<spec> or XDR_CHAT_SCRIPT=<spec>.
 *   <spec> = '<s>:<action>[:<arg>];<s>:<action>[:<arg>];...'  steps at <s> seconds after the overlay was created, or
 *   <spec> = 'live:<file>'                                    every line appended to <file> ('<action>[:<arg>]') runs when read.
 * Steps run on the UI thread. Key steps go through the window's key events (Window::XdrInjectKey: the same listeners, routing and
 * capture as typed keys): open | enter | esc | tab | shifttab | up | down | back | del | left | right | home | end | pgup | pgdn |
 * type:<utf-8 text>. Local lines: say:<ch>|<from>|<text> (a "chat" line with \u escapes through the notice line handler),
 * inject:<json line> (any server line), sys:<text>. Diagnostics: state (logs the box), focusout (as if the window lost focus).
 */
#include "xenia/app/xdr_chat_overlay.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <thread>
#include <utility>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/imgui/imgui.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/hid/input_system.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/ui_event.h"
#include "xenia/ui/virtual_key.h"
#include "xenia/ui/window.h"
#include "xenia/xdr_notice.h"

DECLARE_double(xdr_chat_x);
DECLARE_double(xdr_chat_y);
DECLARE_double(xdr_chat_w);
DECLARE_double(xdr_chat_scale);
DECLARE_double(xdr_chat_fade_s);
DECLARE_int32(xdr_chat_idle_lines);
DECLARE_int32(xdr_chat_open_lines);
DECLARE_string(xdr_chat_script);

namespace xe {
namespace app {
namespace {

using xdr_chat::Channel;

constexpr float kTextPx = 16.0f;      // at 720 lines
constexpr float kLineGap = 1.25f;     // row height / text size
constexpr double kFadeOutS = 1.0;     // the last second of an idle line
constexpr size_t kInputMaxCp = 200;
constexpr size_t kRecallMax = 20;

ImU32 Rgba(int r, int g, int b, float a) { return IM_COL32(r, g, b, static_cast<int>(std::lround(std::clamp(a, 0.0f, 1.0f) * 255.0f))); }

// The channel colours (the user's spec, PLAN_CHAT 6a): instance cyan, fireteam green, global blue, server gold, local notes grey.
ImU32 ChannelColour(Channel ch, float a) {
  switch (ch) {
    case Channel::kInstance: return Rgba(70, 225, 240, a);
    case Channel::kFireteam: return Rgba(115, 232, 115, a);
    case Channel::kGlobal: return Rgba(105, 160, 255, a);
    case Channel::kServer: return Rgba(255, 200, 70, a);
    default: return Rgba(165, 165, 165, a);
  }
}
ImU32 Neutral(float a) { return Rgba(238, 238, 238, a); }
ImU32 Shadow(float a) { return Rgba(0, 0, 0, a * 0.85f); }

float UiScale(const ImGuiIO& io) {
  // the notice overlay's window-height scale (720 lines = 1.0; above 720 in quarter steps), times --xdr_chat_scale
  const float s_raw = io.DisplaySize.y / 720.0f;
  const float s = std::min(3.0f, std::max(0.6f, s_raw > 1.0f ? std::round(s_raw * 4.0f) / 4.0f : s_raw));
  return s * std::clamp(static_cast<float>(cvars::xdr_chat_scale), 0.5f, 3.0f);
}

struct Styled {
  std::string tag;
  std::string rest;
  Channel ch = Channel::kSystem;
};

Styled StyleLine(const xdr_chat::Line& l) {
  Styled st;
  st.ch = l.ch;
  st.tag = std::string("[") + xdr_chat::ChannelName(l.ch) + "]";
  st.rest = l.from.empty() ? l.text : l.from + ": " + l.text;
  return st;
}

size_t Utf8SeqLen(const char* p, const char* end) {
  const uint8_t c = static_cast<uint8_t>(*p);
  size_t n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
  return std::min<size_t>(n, static_cast<size_t>(end - p));
}

// Draws (dl != nullptr) or measures one line: the tag in the channel colour, the rest neutral (server / system lines: all in the
// channel colour), word-wrapped to `w` with a small hanging indent. Returns the height; *right = the rightmost x drawn.
float DrawStyled(ImDrawList* dl, ImFont* font, float px, float x, float y, float w, const Styled& st, float alpha, float s,
                 float* right) {
  const float row_h = px * kLineGap;
  const float indent = px * 0.9f;
  const float space = font->CalcTextSizeA(px, FLT_MAX, 0.0f, " ").x;
  const float tag_w = font->CalcTextSizeA(px, FLT_MAX, 0.0f, st.tag.data(), st.tag.data() + st.tag.size()).x;
  const ImU32 tag_col = ChannelColour(st.ch, alpha);
  const bool all_tag_colour = st.ch == Channel::kServer || st.ch == Channel::kSystem;
  const ImU32 rest_col = all_tag_colour ? tag_col : Neutral(alpha);
  const ImVec2 sh(1.0f * s, 1.0f * s);
  auto text = [&](float tx, float ty, const char* b, const char* e, ImU32 col) {
    if (!dl) return;
    dl->AddText(font, px, ImVec2(tx + sh.x, ty + sh.y), Shadow(alpha), b, e);
    dl->AddText(font, px, ImVec2(tx, ty), col, b, e);
  };
  text(x, y, st.tag.data(), st.tag.data() + st.tag.size(), tag_col);
  float max_x = x + tag_w;
  float cx = x + tag_w + space;
  float cy = y;
  const char* p = st.rest.data();
  const char* end = p + st.rest.size();
  const float scale = px / font->FontSize;
  int guard = 0;
  while (p < end && ++guard < 400) {
    const float avail = x + w - cx;
    const char* eol = avail > 1.0f ? font->CalcWordWrapPositionA(scale, p, end, avail) : p;
    if (eol == p) {
      if (cx > x + indent + 0.5f) {  // nothing fits behind the tag: start a new row
        cy += row_h;
        cx = x + indent;
        continue;
      }
      eol = p + Utf8SeqLen(p, end);  // a single glyph wider than the box
    }
    text(cx, cy, p, eol, rest_col);
    max_x = std::max(max_x, cx + font->CalcTextSizeA(px, FLT_MAX, 0.0f, p, eol).x);
    p = eol;
    while (p < end && *p == ' ') ++p;
    if (p < end) {
      cy += row_h;
      cx = x + indent;
    }
  }
  if (right) *right = max_x;
  return cy - y + row_h;
}

ui::VirtualKey VkForChar(uint32_t cp) {
  if (cp >= 'a' && cp <= 'z') return static_cast<ui::VirtualKey>(static_cast<int>(ui::VirtualKey::kA) + (cp - 'a'));
  if (cp >= 'A' && cp <= 'Z') return static_cast<ui::VirtualKey>(static_cast<int>(ui::VirtualKey::kA) + (cp - 'A'));
  if (cp >= '0' && cp <= '9') return static_cast<ui::VirtualKey>(static_cast<int>(ui::VirtualKey::k0) + (cp - '0'));
  if (cp == ' ') return ui::VirtualKey::kSpace;
  return ui::VirtualKey::kNone;
}

}  // namespace

// ---- the test hook --------------------------------------------------------------------------------------------------------------
class ChatScript {
 public:
  using Post = std::function<void(const std::string& action, const std::string& arg)>;
  ChatScript(const std::string& spec, Post post) : post_(std::move(post)) {
    if (spec.rfind("live:", 0) == 0) {
      live_path_ = spec.substr(5);
    } else {
      size_t start = 0;
      while (start <= spec.size()) {
        size_t end = spec.find(';', start);
        if (end == std::string::npos) end = spec.size();
        const std::string step = spec.substr(start, end - start);
        start = end + 1;
        const size_t c1 = step.find(':');
        if (c1 == std::string::npos) continue;
        Step st;
        st.t = std::strtod(step.c_str(), nullptr);
        Split(step.substr(c1 + 1), &st.action, &st.arg);
        if (!st.action.empty()) steps_.push_back(st);
      }
      std::stable_sort(steps_.begin(), steps_.end(), [](const Step& a, const Step& b) { return a.t < b.t; });
    }
    xdr_chat::Log(fmt::format("script on: {}", live_path_.empty() ? fmt::format("{} timed steps", steps_.size()) : "live " + live_path_));
    thread_ = std::thread([this]() { Run(); });
  }
  ~ChatScript() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
  }

 private:
  struct Step {
    double t = 0;
    std::string action;
    std::string arg;
  };
  static void Split(const std::string& s, std::string* action, std::string* arg) {
    const size_t c = s.find(':');
    *action = s.substr(0, c);
    *arg = c == std::string::npos ? std::string() : s.substr(c + 1);
    while (!action->empty() && (action->back() == ' ' || action->back() == '\r')) action->pop_back();
    while (!action->empty() && action->front() == ' ') action->erase(0, 1);
    while (!arg->empty() && (arg->back() == '\r' || arg->back() == '\n')) arg->pop_back();
  }
  void Run() {
    const auto t0 = std::chrono::steady_clock::now();
    if (!live_path_.empty()) {
      std::streamoff offset = 0;
      std::string pending;
      while (!stop_) {
        std::ifstream f(live_path_, std::ios::binary);
        if (f) {
          f.seekg(0, std::ios::end);
          const std::streamoff size = f.tellg();
          if (size < offset) offset = 0;  // the file was replaced
          if (size > offset) {
            f.seekg(offset);
            std::string chunk(static_cast<size_t>(size - offset), '\0');
            f.read(&chunk[0], static_cast<std::streamsize>(chunk.size()));
            offset = size;
            pending += chunk;
            size_t nl;
            while ((nl = pending.find('\n')) != std::string::npos) {
              std::string line = pending.substr(0, nl);
              pending.erase(0, nl + 1);
              std::string action, arg;
              Split(line, &action, &arg);
              if (!action.empty()) post_(action, arg);
            }
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
      }
      return;
    }
    for (const Step& st : steps_) {
      while (!stop_ && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < st.t) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      if (stop_) return;
      post_(st.action, st.arg);
    }
  }

  Post post_;
  std::string live_path_;
  std::vector<Step> steps_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

// ---- the dialog ------------------------------------------------------------------------------------------------------------------
class ChatDialog final : public ui::ImGuiDialog {
 public:
  ChatDialog(ui::ImGuiDrawer* drawer, ChatOverlay* overlay) : ui::ImGuiDialog(drawer), overlay_(overlay) {}

  // Closed: draws only, no input. Open: the drawer listens to the window and marks the keys handled.
  bool IsPassiveOverlay() const override { return !overlay_->open_; }
  bool CapturesKeyboard() const override { return overlay_->open_; }

 protected:
  void OnClose() override { overlay_->DialogClosed(this); }
  void OnDraw(ImGuiIO& io) override;

 private:
  bool DrawIdle(ImGuiIO& io, double now);
  void DrawOpen(ImGuiIO& io);
  static int InputCallback(ImGuiInputTextCallbackData* data);

  ChatOverlay* overlay_;
  bool input_active_ = false;
};

void ChatDialog::OnDraw(ImGuiIO& io) {
  const double now = xdr_notice::Now();
  if (overlay_->open_) {
    DrawOpen(io);
    return;
  }
  input_active_ = false;
  if (!DrawIdle(io, now)) Close();
}

bool ChatDialog::DrawIdle(ImGuiIO& io, double now) {
  const double fade = std::max(1.0, static_cast<double>(cvars::xdr_chat_fade_s));
  const int max_lines = std::clamp(static_cast<int>(cvars::xdr_chat_idle_lines), 1, 30);
  std::vector<xdr_chat::Line> lines = xdr_chat::Snapshot(static_cast<size_t>(max_lines));
  lines.erase(std::remove_if(lines.begin(), lines.end(), [&](const xdr_chat::Line& l) { return now - l.at >= fade; }), lines.end());
  if (lines.empty()) return false;
  const float w = io.DisplaySize.x, h = io.DisplaySize.y;
  const float s = UiScale(io);
  const float px = kTextPx * s;
  ImFont* font = overlay_->drawer_->XdrChatFont(px);
  if (!font) return false;
  const float x0 = w * static_cast<float>(cvars::xdr_chat_x);
  const float box_w = w * static_cast<float>(cvars::xdr_chat_w);
  const float pad = 5.0f * s;
  // the newest line sits where the open box's newest line sits (above its input row)
  float bottom = h * static_cast<float>(cvars::xdr_chat_y) - (px + 12.0f * s) - 4.0f * s - pad;
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
    const double age = now - it->at;
    const float a = static_cast<float>(std::min(1.0, (fade - age) / kFadeOutS));
    const Styled st = StyleLine(*it);
    float right = 0;
    const float lh = DrawStyled(nullptr, font, px, x0 + pad, 0, box_w - 2 * pad, st, a, s, &right);
    const float top = bottom - lh;
    if (top < h * 0.25f) break;  // never climb into the notice band
    // a faint backing so the colours read on bright snow and dark rooms alike
    dl->AddRectFilled(ImVec2(x0, top - 1.0f * s), ImVec2(right + pad, bottom + 1.0f * s), Rgba(0, 0, 0, 0.32f * a), 3.0f * s);
    DrawStyled(dl, font, px, x0 + pad, top, box_w - 2 * pad, st, a, s, nullptr);
    bottom = top - 2.0f * s;
  }
  return true;
}

int ChatDialog::InputCallback(ImGuiInputTextCallbackData* data) {
  ChatOverlay* o = static_cast<ChatOverlay*>(data->UserData);
  if (data->EventFlag == ImGuiInputTextFlags_CallbackHistory) {
    if (o->sent_.empty()) return 0;
    if (data->EventKey == ImGuiKey_UpArrow) {
      if (o->recall_ < 0) {
        o->recall_draft_.assign(data->Buf, static_cast<size_t>(data->BufTextLen));
        o->recall_ = static_cast<int>(o->sent_.size()) - 1;
      } else if (o->recall_ > 0) {
        --o->recall_;
      }
    } else if (data->EventKey == ImGuiKey_DownArrow) {
      if (o->recall_ < 0) return 0;
      ++o->recall_;
    }
    const std::string& text = (o->recall_ >= 0 && o->recall_ < static_cast<int>(o->sent_.size())) ? o->sent_[o->recall_] : o->recall_draft_;
    if (o->recall_ >= static_cast<int>(o->sent_.size())) o->recall_ = -1;
    data->DeleteChars(0, data->BufTextLen);
    data->InsertChars(0, text.data(), text.data() + text.size());
    return 0;
  }
  if (data->EventFlag == ImGuiInputTextFlags_CallbackEdit) {
    // the 200-character cap (code points), also for a paste
    size_t cps = 0;
    int i = 0;
    for (; i < data->BufTextLen; ++i) {
      if ((static_cast<uint8_t>(data->Buf[i]) & 0xC0) != 0x80) {
        if (cps == kInputMaxCp) break;
        ++cps;
      }
    }
    if (i < data->BufTextLen) data->DeleteChars(i, data->BufTextLen - i);
  }
  return 0;
}

void ChatDialog::DrawOpen(ImGuiIO& io) {
  ChatOverlay& o = *overlay_;
  const float w = io.DisplaySize.x, h = io.DisplaySize.y;
  const float s = UiScale(io);
  const float px = kTextPx * s;
  ImFont* font = o.drawer_->XdrChatFont(px);
  if (!font) font = io.Fonts->Fonts[0];
  const int open_lines = std::clamp(static_cast<int>(cvars::xdr_chat_open_lines), 3, 40);
  const float pad = 5.0f * s;
  const float row_h = px * kLineGap;
  const float input_h = px + 12.0f * s;
  const float lines_h = open_lines * row_h;
  const float x0 = w * static_cast<float>(cvars::xdr_chat_x);
  const float box_w = w * static_cast<float>(cvars::xdr_chat_w);
  const float bottom = h * static_cast<float>(cvars::xdr_chat_y);
  const float top = std::max(0.0f, bottom - input_h - 4.0f * s - lines_h - 2 * pad);

  ImGui::SetNextWindowPos(ImVec2(x0, top));
  ImGui::SetNextWindowSize(ImVec2(box_w, bottom - top));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f * s, 4.0f * s));
  ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 6.0f * s);
  ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, Rgba(0, 0, 0, 0.0f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, Rgba(255, 255, 255, 0.25f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, Rgba(255, 255, 255, 0.4f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, Rgba(255, 255, 255, 0.5f));
  const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                 ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse |
                                 ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav;
  if (ImGui::Begin("##xdr_chat", nullptr, flags)) {
    ImGui::PushFont(font);
    ImGui::SetWindowFontScale(px / font->FontSize);
    ImDrawList* wdl = ImGui::GetWindowDrawList();
    // the translucent panel (the game stays visible through it)
    wdl->AddRectFilled(ImVec2(x0, top), ImVec2(x0 + box_w, bottom), Rgba(0, 0, 0, 0.42f), 4.0f * s);

    // the scrollback: every line in the ring, the newest at the bottom
    const std::vector<xdr_chat::Line> lines = xdr_chat::Snapshot(200);
    const uint64_t serial = xdr_chat::Serial();
    ImGui::BeginChild("##xdr_chat_lines", ImVec2(0, lines_h), false, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav);
    {
      ImDrawList* cdl = ImGui::GetWindowDrawList();
      const ImVec2 origin = ImGui::GetCursorScreenPos();
      const float text_w = ImGui::GetContentRegionAvail().x - 2.0f * s;
      const bool was_at_end = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;
      // measure first: with fewer lines than the box holds, they sit at its bottom (next to the input line, where the idle lines are)
      std::vector<float> heights;
      heights.reserve(lines.size());
      float total = 0;
      for (const xdr_chat::Line& l : lines) {
        heights.push_back(DrawStyled(nullptr, font, px, origin.x, 0, text_w, StyleLine(l), 1.0f, s, nullptr));
        total += heights.back();
      }
      const float lead = std::max(0.0f, lines_h - total - 2.0f * s);
      float y = origin.y + lead;
      const float clip_top = ImGui::GetWindowPos().y - row_h * 4, clip_bottom = ImGui::GetWindowPos().y + lines_h + row_h;
      for (size_t i = 0; i < lines.size(); ++i) {
        const float lh = heights[i];
        if (y + lh >= clip_top && y <= clip_bottom) DrawStyled(cdl, font, px, origin.x, y, text_w, StyleLine(lines[i]), 1.0f, s, nullptr);
        y += lh;
      }
      ImGui::Dummy(ImVec2(text_w, std::max(1.0f, y - origin.y)));
      if (o.scroll_to_end_ || (serial != o.seen_serial_ && was_at_end)) {
        ImGui::SetScrollHereY(1.0f);
        o.scroll_to_end_ = false;
      }
      if (o.scroll_pages_ != 0) {
        ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() + o.scroll_pages_ * lines_h * 0.8f, 0.0f, ImGui::GetScrollMaxY()));
        o.scroll_pages_ = 0;
      }
      o.seen_serial_ = serial;
    }
    ImGui::EndChild();

    // the input row: the channel chip, then the line
    const ImVec2 row = ImGui::GetCursorScreenPos();
    const xdr_chat::ChannelInfo info = xdr_chat::Info(o.channel_);
    const bool link = xdr_notice::LinkUp();
    std::string chip = std::string("[") + xdr_chat::ChannelName(o.channel_);
    if (info.n >= 0) chip += " " + std::to_string(info.n);
    chip += "]";
    const float chip_w = font->CalcTextSizeA(px, FLT_MAX, 0.0f, chip.data(), chip.data() + chip.size()).x;
    const float text_y = row.y + (input_h - px) * 0.5f - 1.0f * s;
    wdl->AddRectFilled(ImVec2(row.x - 2.0f * s, row.y), ImVec2(x0 + box_w - pad, row.y + input_h), Rgba(0, 0, 0, 0.35f), 3.0f * s);
    wdl->AddText(font, px, ImVec2(row.x + 1.0f * s, text_y + 1.0f * s), Shadow(1.0f), chip.data(), chip.data() + chip.size());
    wdl->AddText(font, px, ImVec2(row.x, text_y), ChannelColour(o.channel_, link ? 1.0f : 0.45f), chip.data(), chip.data() + chip.size());
    ImGui::SetCursorScreenPos(ImVec2(row.x + chip_w + 6.0f * s, row.y + (input_h - ImGui::GetFrameHeight()) * 0.5f));
    ImGui::PushItemWidth(std::max(40.0f * s, x0 + box_w - pad - (row.x + chip_w + 6.0f * s)));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, Rgba(0, 0, 0, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, Rgba(0, 0, 0, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, Rgba(0, 0, 0, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, Neutral(1.0f));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, Rgba(200, 200, 200, 0.55f));
    ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, Rgba(105, 160, 255, 0.35f));
    if (o.focus_input_ || !input_active_) {
      ImGui::SetKeyboardFocusHere();
      o.focus_input_ = false;
    }
    const bool enter = ImGui::InputTextWithHint(
        "##xdr_chat_input", link ? "Tab: channel   Enter: send   Esc: close" : "not connected", o.input_, sizeof(o.input_),
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackHistory | ImGuiInputTextFlags_CallbackEdit, InputCallback, &o);
    input_active_ = ImGui::IsItemActive();
    ImGui::PopStyleColor(6);
    ImGui::PopItemWidth();
    ImGui::PopFont();
    if (enter) {
      const std::string text(o.input_);
      bool keep_open = false;
      if (text.find_first_not_of(' ') != std::string::npos) {
        if (xdr_chat::Send(o.channel_, text)) {
          if (o.sent_.empty() || o.sent_.back() != text) o.sent_.push_back(text);
          if (o.sent_.size() > kRecallMax) o.sent_.erase(o.sent_.begin());
          o.input_[0] = '\0';
        } else {
          keep_open = true;  // not connected: the draft stays in the box
          o.focus_input_ = true;
        }
      } else {
        o.input_[0] = '\0';
      }
      o.recall_ = -1;
      if (!keep_open) o.Close();
    }
  }
  ImGui::End();
  ImGui::PopStyleColor(4);
  ImGui::PopStyleVar(4);
}

// ---- the overlay -----------------------------------------------------------------------------------------------------------------
ChatOverlay::ChatOverlay(ui::ImGuiDrawer* drawer, ui::WindowedAppContext& app_context, ui::Window* window)
    : drawer_(drawer), window_(window), guard_(std::make_shared<Guard>()) {
  guard_->overlay = this;
  std::shared_ptr<Guard> guard = guard_;
  ui::WindowedAppContext* ctx = &app_context;
  xdr_chat::SetOnChange([guard, ctx]() {
    ctx->CallInUIThreadDeferred([guard]() {
      std::lock_guard<std::mutex> lock(guard->mu);
      if (guard->overlay) guard->overlay->Sync();
    });
  });
  std::string spec = cvars::xdr_chat_script;
  if (spec.empty()) {
    const char* e = std::getenv("XDR_CHAT_SCRIPT");
    if (e) spec = e;
  }
  if (!spec.empty()) {
    script_ = std::make_unique<ChatScript>(spec, [guard, ctx](const std::string& action, const std::string& arg) {
      ctx->CallInUIThreadDeferred([guard, action, arg]() {
        std::lock_guard<std::mutex> lock(guard->mu);
        if (guard->overlay) guard->overlay->RunScriptStep(action, arg);
      });
    });
  }
  xdr_chat::Log(fmt::format("overlay on: x={:.3f} y={:.3f} w={:.3f} scale={:.2f} fade_s={:.1f}", cvars::xdr_chat_x, cvars::xdr_chat_y,
                            cvars::xdr_chat_w, cvars::xdr_chat_scale, cvars::xdr_chat_fade_s));
}

ChatOverlay::~ChatOverlay() {
  script_.reset();  // its thread posts nothing after this
  xdr_chat::SetOnChange(nullptr);
  {
    std::lock_guard<std::mutex> lock(guard_->mu);
    guard_->overlay = nullptr;
  }
  SetCapture(false);
  open_ = false;
  if (dialog_) {
    ChatDialog* d = dialog_;
    dialog_ = nullptr;
    delete d;
  }
}

void ChatOverlay::SetCapture(bool on) { hid::XdrSetKeyboardCaptured(on); }

void ChatOverlay::Sync() {
  if (dialog_) return;
  if (!open_) {
    // attach only when an idle line is to be shown
    const double now = xdr_notice::Now();
    const double fade = std::max(1.0, static_cast<double>(cvars::xdr_chat_fade_s));
    bool any = false;
    for (const auto& l : xdr_chat::Snapshot(static_cast<size_t>(std::clamp(static_cast<int>(cvars::xdr_chat_idle_lines), 1, 30)))) {
      if (now - l.at < fade) any = true;
    }
    if (!any) return;
  }
  dialog_ = new ChatDialog(drawer_, this);  // registers itself with the drawer
}

void ChatOverlay::DialogClosed(ChatDialog* dialog) {
  if (dialog_ == dialog) dialog_ = nullptr;
}

void ChatOverlay::Open() {
  if (open_) return;
  open_ = true;
  focus_input_ = true;
  scroll_to_end_ = true;
  recall_ = -1;
  SetCapture(true);
  if (dialog_) {
    drawer_->RefreshInputListener();  // the attached (passive) dialog now takes input
  } else {
    dialog_ = new ChatDialog(drawer_, this);
  }
  xdr_chat::Log(fmt::format("open ch={}", xdr_chat::ChannelName(channel_)));
}

void ChatOverlay::Close() {
  if (!open_) return;
  open_ = false;
  SetCapture(false);
  drawer_->RefreshInputListener();  // deferred to the end of the frame when called while drawing
  xdr_chat::Log(fmt::format("close draft_len={}", xdr_chat::Utf8Count(input_)));
}

bool ChatOverlay::OnWindowKeyDown(ui::KeyEvent& e) {
  const ui::VirtualKey vk = e.virtual_key();
  if (vk == ui::VirtualKey::kReturn) {
    if (enter_down_) {
      // an auto-repeat of a held Enter (no key-up since its key-down): swallowed, so holding Enter does not open / close in turn
      e.set_handled(true);
      return true;
    }
    enter_down_ = true;
  }
  if (!open_) {
    if (vk == ui::VirtualKey::kReturn && !e.is_alt_pressed() && !e.is_ctrl_pressed()) {
      Open();
      e.set_handled(true);
      return true;
    }
    return false;
  }
  switch (vk) {
    case ui::VirtualKey::kEscape:
      Close();  // the draft stays
      e.set_handled(true);
      return true;
    case ui::VirtualKey::kTab: {
      const int step = e.is_shift_pressed() ? xdr_chat::kSendChannels - 1 : 1;
      channel_ = static_cast<Channel>((static_cast<int>(channel_) + step) % xdr_chat::kSendChannels);
      xdr_chat::Log(fmt::format("channel {}", xdr_chat::ChannelName(channel_)));
      e.set_handled(true);
      return true;
    }
    case ui::VirtualKey::kPrior:
      --scroll_pages_;
      e.set_handled(true);
      return true;
    case ui::VirtualKey::kNext:
      ++scroll_pages_;
      e.set_handled(true);
      return true;
    default:
      return true;  // the ImGui drawer takes it (and marks it handled)
  }
}

void ChatOverlay::OnWindowKeyUp(ui::KeyEvent& e) {
  if (e.virtual_key() == ui::VirtualKey::kReturn) enter_down_ = false;
}

void ChatOverlay::OnFocusLost() {
  enter_down_ = false;
  if (open_) {
    xdr_chat::Log("focus lost: the box closes, the draft stays");
    Close();
  }
}

void ChatOverlay::InjectKey(int vk, uint32_t key_char, bool shift, bool ctrl) {
  if (!window_) return;
  ui::KeyEvent down(window_, static_cast<ui::VirtualKey>(vk), 1, false, shift, ctrl, false, false);
  down.set_key_char(key_char);
  window_->XdrInjectKey(down, 0);
  if (key_char >= 0x20 && key_char != 0x7F) {
    ui::KeyEvent ch(window_, static_cast<ui::VirtualKey>(vk), 1, false, shift, ctrl, false, false);
    ch.set_key_char(key_char);
    window_->XdrInjectKey(ch, 2);
  }
  ui::KeyEvent up(window_, static_cast<ui::VirtualKey>(vk), 1, true, shift, ctrl, false, false);
  up.set_key_char(key_char);
  window_->XdrInjectKey(up, 1);
}

void ChatOverlay::RunScriptStep(const std::string& action, const std::string& arg) {
  xdr_chat::Log(fmt::format("script {}{}{}", action, arg.empty() ? "" : " ", arg));
  using VK = ui::VirtualKey;
  struct KeyStep {
    const char* name;
    VK vk;
    bool shift;
  };
  static const KeyStep kKeys[] = {
      {"open", VK::kReturn, false}, {"enter", VK::kReturn, false}, {"esc", VK::kEscape, false}, {"tab", VK::kTab, false},
      {"shifttab", VK::kTab, true}, {"up", VK::kUp, false},         {"down", VK::kDown, false},   {"back", VK::kBack, false},
      {"del", VK::kDelete, false},  {"left", VK::kLeft, false},     {"right", VK::kRight, false}, {"home", VK::kHome, false},
      {"end", VK::kEnd, false},     {"pgup", VK::kPrior, false},    {"pgdn", VK::kNext, false},
  };
  for (const KeyStep& k : kKeys) {
    if (action == k.name) {
      InjectKey(static_cast<int>(k.vk), 0, k.shift, false);
      return;
    }
  }
  if (action == "type") {
    for (uint32_t cp : xdr_chat::Utf8Decode(arg)) {
      const bool upper = (cp >= 'A' && cp <= 'Z');
      InjectKey(static_cast<int>(VkForChar(cp)), cp, upper, false);
    }
    return;
  }
  if (action == "say") {
    // say:<ch>|<from>|<text>: a server "chat" line built here (non-ASCII as \u escapes: the decoder is exercised)
    const size_t a = arg.find('|');
    const size_t b = a == std::string::npos ? std::string::npos : arg.find('|', a + 1);
    if (b == std::string::npos) {
      xdr_chat::Log("script say needs <ch>|<from>|<text>");
      return;
    }
    static long long id = 900000;
    const std::string line = fmt::format("{{\"type\":\"chat\",\"id\":{},\"ch\":\"{}\",\"from\":\"{}\",\"from_x\":\"\",\"text\":\"{}\",\"t\":0}}", ++id,
                                         xdr_chat::JsonEscapeAscii(arg.substr(0, a)), xdr_chat::JsonEscapeAscii(arg.substr(a + 1, b - a - 1)),
                                         xdr_chat::JsonEscapeAscii(arg.substr(b + 1)));
    xdr_chat::HandleNoticeLine("chat", line);
    return;
  }
  if (action == "inject") {
    xdr_notice::JsonValue root;
    if (!xdr_notice::ParseJson(arg, &root)) {
      xdr_chat::Log("script inject: not a JSON object");
      return;
    }
    const xdr_notice::JsonValue* type = root.Get("type");
    if (!type || type->kind != xdr_notice::JsonValue::kStr || !xdr_chat::HandleNoticeLine(type->s, arg)) {
      xdr_chat::Log("script inject: not a chat line");
    }
    return;
  }
  if (action == "sys") {
    xdr_chat::AddSystemLine(arg);
    return;
  }
  if (action == "focusout") {
    OnFocusLost();
    return;
  }
  if (action == "state") {
    const auto lines = xdr_chat::Snapshot(1);
    xdr_chat::Log(fmt::format("state open={} ch={} input=\"{}\" input_cp={} dialog={} link={} last=\"{}\"", open_ ? "true" : "false",
                              xdr_chat::ChannelName(channel_), xdr_chat::LogText() ? std::string(input_) : std::string("-"),
                              xdr_chat::Utf8Count(input_), dialog_ ? "attached" : "none", xdr_notice::LinkUp() ? "up" : "down",
                              lines.empty() || !xdr_chat::LogText() ? std::string() : lines.back().text));
    return;
  }
  xdr_chat::Log(fmt::format("script: unknown step '{}'", action));
}

}  // namespace app
}  // namespace xe
