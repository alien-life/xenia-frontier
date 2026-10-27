/**
 * XeniaDestiny (CHAT-C): the chat core (see xdr_chat.h). The ring and the channel state sit under one mutex; the notice client
 * thread writes them (HandleNoticeLine), the UI thread reads them (Snapshot) and sends (Send).
 */
#include "xenia/xdr_chat.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <mutex>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/xdr_notice.h"

DEFINE_bool(xdr_chat, true,
            "XeniaDestiny: the in-game text chat (Enter opens it). Only with the notice link (XDR_NOTICE); false = no chat, the "
            "session is as before.",
            "XeniaDestiny");
DEFINE_double(xdr_chat_x, 0.025, "XeniaDestiny: chat box left edge, as a fraction of the window width.", "XeniaDestiny");
DEFINE_double(xdr_chat_y, 0.775,
              "XeniaDestiny: chat box bottom edge, as a fraction of the window height (default: just above the weapons block).",
              "XeniaDestiny");
DEFINE_double(xdr_chat_w, 0.34, "XeniaDestiny: chat box width, as a fraction of the window width.", "XeniaDestiny");
DEFINE_double(xdr_chat_scale, 1.0, "XeniaDestiny: chat text size factor (on top of the window-height scale).", "XeniaDestiny");
DEFINE_double(xdr_chat_fade_s, 12.0, "XeniaDestiny: seconds a new chat line stays on screen while the box is closed.",
              "XeniaDestiny");
DEFINE_int32(xdr_chat_idle_lines, 6, "XeniaDestiny: lines shown while the chat box is closed.", "XeniaDestiny");
DEFINE_int32(xdr_chat_open_lines, 12, "XeniaDestiny: lines shown while the chat box is open (more by scrolling).",
             "XeniaDestiny");
DEFINE_bool(xdr_chat_log_text, false, "XeniaDestiny: write chat text into the log (test runs).", "XeniaDestiny");
DEFINE_string(xdr_chat_script, "",
              "XeniaDestiny (test only): timed chat steps '<s>:<action>[:<arg>];...' or 'live:<file>' (see xdr_chat_overlay.cc).",
              "XeniaDestiny");

namespace xe {
namespace xdr_chat {
namespace {

constexpr size_t kRingMax = 200;
constexpr size_t kTextMaxCp = 400;   // display cap (the server sends <= 200)
constexpr size_t kFromMaxCp = 32;
constexpr size_t kTitleMaxCp = 24;   // XeniaDestiny (CMD-2): "[CROTA BREAKER]" and longer names fit
constexpr size_t kTitlesMax = 32;    // XeniaDestiny (CMD-2): entries kept per list of a "titles" push
constexpr int kLogCap = 300;
constexpr double kHistoryAt = -1.0e9;  // history lines never pop up while the box is closed

struct State {
  std::mutex mu;
  std::deque<Line> ring;
  ChannelInfo info[kSendChannels];
  uint64_t serial = 0;
  uint64_t next_seq = 1;
  std::function<void()> on_change;
  std::atomic<int> log_lines{0};
  std::atomic<long long> next_cid{1};
  Titles titles;              // XeniaDestiny (CMD-2): the last "titles" push (self_name: the push's "name" only)
  std::string profile_name;   // XeniaDestiny (CMD-2): SetSelfName
};

State* S() {
  static State* s = new State();  // never destroyed (the notice thread may outlive static destructors)
  return s;
}

bool IsBidiOrInvisible(uint32_t cp) {
  return (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069) || (cp >= 0x200B && cp <= 0x200F) || cp == 0xFEFF ||
         cp == 0x2028 || cp == 0x2029 || cp == 0x061C;
}

// Control characters become spaces, bidi / zero-width characters are dropped, runs of spaces collapse, the ends are trimmed.
std::string Clean(const std::string& in, size_t max_cp) {
  std::string out;
  size_t n = 0;
  bool space = false;
  for (uint32_t cp : Utf8Decode(in)) {
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) cp = ' ';
    if (IsBidiOrInvisible(cp)) continue;
    if (cp == ' ') {
      space = !out.empty();
      continue;
    }
    if (space) {
      if (n + 1 >= max_cp) break;
      out.push_back(' ');
      ++n;
      space = false;
    }
    if (n >= max_cp) break;
    Utf8Append(&out, cp);
    ++n;
  }
  return out;
}

bool ChannelFromName(const std::string& s, Channel* out) {
  if (s == "instance") *out = Channel::kInstance;
  else if (s == "fireteam") *out = Channel::kFireteam;
  else if (s == "global") *out = Channel::kGlobal;
  else if (s == "server") *out = Channel::kServer;
  else return false;
  return true;
}

void Notify() {
  std::function<void()> fn;
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    fn = S()->on_change;
  }
  if (fn) fn();
}

// Adds a line to the ring (caller holds the mutex). False when a line of the same server id is already there.
bool PushLocked(Line l) {
  State* s = S();
  if (l.id >= 0) {
    for (const Line& o : s->ring) {
      if (o.id == l.id) return false;
    }
  }
  l.seq = s->next_seq++;
  s->ring.push_back(std::move(l));
  while (s->ring.size() > kRingMax) s->ring.pop_front();
  s->serial++;
  return true;
}

// XeniaDestiny (CMD-2): [r, g, b] (numbers 0-255) -> out; false (out unchanged) for anything else.
bool RgbFromJson(const xdr_notice::JsonValue* v, uint8_t out[3]) {
  if (!v || v->kind != xdr_notice::JsonValue::kArr || v->vals.size() != 3) return false;
  uint8_t c[3];
  for (int i = 0; i < 3; ++i) {
    if (v->vals[i].kind != xdr_notice::JsonValue::kNum) return false;
    double d = v->vals[i].n;
    if (!(d >= 0.0)) d = 0.0;
    if (d > 255.0) d = 255.0;
    c[i] = static_cast<uint8_t>(d + 0.5);
  }
  std::copy(c, c + 3, out);
  return true;
}

// XeniaDestiny (CMD-2): {"id","name","rgb"} -> out; false without an id or a name.
bool TitleFromJson(const xdr_notice::JsonValue& o, Title* out) {
  if (o.kind != xdr_notice::JsonValue::kObj) return false;
  const xdr_notice::JsonValue* id = o.Get("id");
  const xdr_notice::JsonValue* name = o.Get("name");
  if (!id || id->kind != xdr_notice::JsonValue::kStr || !name || name->kind != xdr_notice::JsonValue::kStr) return false;
  out->id = Clean(id->s, 32);
  out->name = Clean(name->s, kTitleMaxCp);
  RgbFromJson(o.Get("rgb"), out->rgb);
  return !out->id.empty() && !out->name.empty();
}

bool LineFromJson(const xdr_notice::JsonValue& o, bool history, Line* out) {
  if (o.kind != xdr_notice::JsonValue::kObj) return false;
  auto str = [&o](const char* k) {
    const xdr_notice::JsonValue* v = o.Get(k);
    return (v && v->kind == xdr_notice::JsonValue::kStr) ? v->s : std::string();
  };
  Channel ch;
  if (!ChannelFromName(str("ch"), &ch)) return false;
  const std::string kind = str("kind");
  if (kind == "server") ch = Channel::kServer;
  const xdr_notice::JsonValue* id = o.Get("id");
  out->id = (id && id->kind == xdr_notice::JsonValue::kNum) ? static_cast<int64_t>(id->n) : -1;
  out->ch = ch;
  out->from = ch == Channel::kServer ? std::string() : Clean(str("from"), kFromMaxCp);
  out->from_x = Clean(str("from_x"), 16);
  out->text = Clean(str("text"), kTextMaxCp);
  out->at = history ? kHistoryAt : xdr_notice::Now();
  // XeniaDestiny (CMD-2): the sender's title (player lines only; the colour stays neutral when title_rgb is missing or malformed)
  if (ch != Channel::kServer && !out->from.empty()) {
    out->title = Clean(str("title"), kTitleMaxCp);
    if (!out->title.empty()) {
      RgbFromJson(o.Get("title_rgb"), out->title_rgb);
      // a name that already carries the title (the form for clients without the cap, "[Crota Breaker] xtc") is not shown twice
      const std::string pre = "[" + out->title + "] ";
      if (out->from.size() > pre.size() &&
          std::equal(pre.begin(), pre.end(), out->from.begin(), [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); })) {
        out->from.erase(0, pre.size());
      }
    }
  }
  return !out->text.empty();
}

std::string WhyText(const std::string& why) {
  if (why == "muted") return "you are muted";
  if (why == "rate") return "too fast - wait a moment";
  if (why == "empty") return "empty message";
  if (why == "no_channel") return "nobody can read that channel now";
  if (why == "off") return "chat is off on this server";
  if (why == "too_long") return "message too long";
  return "message not sent";
}

void HandleChat(const xdr_notice::JsonValue& root) {
  Line l;
  if (!LineFromJson(root, false, &l)) {
    Log("chat line ignored (bad channel or empty text)");
    return;
  }
  bool added;
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    added = PushLocked(l);
  }
  if (LogText()) {
    Log(fmt::format("recv id={} ch={} from={}{} text=\"{}\"{}", l.id, ChannelName(l.ch), l.from,
                    l.title.empty() ? std::string() : fmt::format(" title=\"{}\" rgb={},{},{}", l.title, l.title_rgb[0], l.title_rgb[1], l.title_rgb[2]),
                    l.text, added ? "" : " (duplicate)"));
  } else {
    Log(fmt::format("recv id={} ch={} len={}{}", l.id, ChannelName(l.ch), Utf8Count(l.text), added ? "" : " (duplicate)"));
  }
  if (added) Notify();
}

void HandleHistory(const xdr_notice::JsonValue& root) {
  const xdr_notice::JsonValue* lines = root.Get("lines");
  int added = 0, total = 0;
  if (lines && lines->kind == xdr_notice::JsonValue::kArr) {
    std::lock_guard<std::mutex> lock(S()->mu);
    for (const auto& v : lines->vals) {
      ++total;
      Line l;
      if (LineFromJson(v, true, &l) && PushLocked(l)) ++added;
    }
  }
  Log(fmt::format("history lines={} added={}", total, added));
  if (added) Notify();
}

void HandleAck(const xdr_notice::JsonValue& root) {
  const xdr_notice::JsonValue* ok = root.Get("ok");
  if (ok && ok->kind == xdr_notice::JsonValue::kBool && ok->b) return;  // accepted: the echo shows it
  const xdr_notice::JsonValue* why = root.Get("why");
  const xdr_notice::JsonValue* msg = root.Get("msg");
  const std::string w = (why && why->kind == xdr_notice::JsonValue::kStr) ? why->s : std::string();
  std::string m = (msg && msg->kind == xdr_notice::JsonValue::kStr) ? Clean(msg->s, 160) : std::string();
  if (m.empty()) m = WhyText(w);
  const xdr_notice::JsonValue* cid = root.Get("cid");
  Log(fmt::format("ack refused cid={} why={}", cid && cid->kind == xdr_notice::JsonValue::kNum ? static_cast<long long>(cid->n) : -1,
                  w));
  AddSystemLine(m);
}

// XeniaDestiny (CMD-2): {"type":"titles","have":[..],"all":[..],"equipped":id|null[,"name":".."]}
void HandleTitles(const xdr_notice::JsonValue& root) {
  Titles t;
  t.known = true;
  auto list = [&root](const char* key, std::vector<Title>* out) {
    const xdr_notice::JsonValue* a = root.Get(key);
    if (!a || a->kind != xdr_notice::JsonValue::kArr) return;
    for (const auto& v : a->vals) {
      Title ti;
      if (out->size() < kTitlesMax && TitleFromJson(v, &ti)) out->push_back(ti);
    }
  };
  list("have", &t.have);
  list("all", &t.all);
  const xdr_notice::JsonValue* eq = root.Get("equipped");
  if (eq && eq->kind == xdr_notice::JsonValue::kStr) t.equipped = Clean(eq->s, 32);
  const xdr_notice::JsonValue* name = root.Get("name");
  if (name && name->kind == xdr_notice::JsonValue::kStr) t.self_name = Clean(name->s, kFromMaxCp);
  Log(fmt::format("titles have={} all={} equipped={}", t.have.size(), t.all.size(), t.equipped.empty() ? "none" : t.equipped));
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    S()->titles = std::move(t);
    S()->serial++;
  }
  Notify();
}

void HandleState(const xdr_notice::JsonValue& root) {
  const xdr_notice::JsonValue* ch = root.Get("ch");
  if (!ch || ch->kind != xdr_notice::JsonValue::kObj) return;
  static const char* kNames[kSendChannels] = {"instance", "fireteam", "global"};
  std::string summary;
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    for (int i = 0; i < kSendChannels; ++i) {
      const xdr_notice::JsonValue* c = ch->Get(kNames[i]);
      ChannelInfo info;
      if (c && c->kind == xdr_notice::JsonValue::kObj) {
        const xdr_notice::JsonValue* n = c->Get("n");
        const xdr_notice::JsonValue* label = c->Get("label");
        if (n && n->kind == xdr_notice::JsonValue::kNum) info.n = static_cast<int>(n->n);
        if (label && label->kind == xdr_notice::JsonValue::kStr) info.label = Clean(label->s, 48);
      }
      S()->info[i] = info;
      summary += fmt::format(" {}={}", kNames[i], info.n);
    }
    S()->serial++;
  }
  static std::string last;
  if (summary != last) {
    last = summary;
    Log("state" + summary);
  }
  Notify();
}

}  // namespace

const char* ChannelName(Channel ch) {
  switch (ch) {
    case Channel::kInstance: return "instance";
    case Channel::kFireteam: return "fireteam";
    case Channel::kGlobal: return "global";
    case Channel::kServer: return "server";
    default: return "chat";
  }
}

bool Enabled() {
  static const bool on = cvars::xdr_chat && xdr_notice::Enabled();
  return on;
}

std::vector<std::string> Caps() { return {"chat", "titles"}; }  // XeniaDestiny (CMD-2): + titles

bool HandleNoticeLine(const std::string& type, const std::string& line) {
  if (type != "chat" && type != "chat_ack" && type != "chat_state" && type != "chat_history" && type != "titles") return false;
  if (!Enabled()) return false;
  xdr_notice::JsonValue root;
  if (!xdr_notice::ParseJson(line, &root)) {
    Log(fmt::format("bad {} line ignored ({} bytes)", type, line.size()));
    return true;
  }
  if (type == "chat") HandleChat(root);
  else if (type == "chat_history") HandleHistory(root);
  else if (type == "chat_ack") HandleAck(root);
  else if (type == "titles") HandleTitles(root);  // XeniaDestiny (CMD-2)
  else HandleState(root);
  return true;
}

void SetOnChange(std::function<void()> fn) {
  std::lock_guard<std::mutex> lock(S()->mu);
  S()->on_change = std::move(fn);
}

uint64_t Serial() {
  std::lock_guard<std::mutex> lock(S()->mu);
  return S()->serial;
}

std::vector<Line> Snapshot(size_t max) {
  std::lock_guard<std::mutex> lock(S()->mu);
  const auto& r = S()->ring;
  const size_t n = std::min(max, r.size());
  return std::vector<Line>(r.end() - n, r.end());
}

ChannelInfo Info(Channel ch) {
  const int i = static_cast<int>(ch);
  if (i < 0 || i >= kSendChannels) return ChannelInfo();
  std::lock_guard<std::mutex> lock(S()->mu);
  return S()->info[i];
}

Titles TitlesSnapshot() {
  std::lock_guard<std::mutex> lock(S()->mu);
  Titles t = S()->titles;
  if (t.self_name.empty()) t.self_name = S()->profile_name;
  return t;
}

void SetSelfName(const std::string& utf8_name) {
  std::lock_guard<std::mutex> lock(S()->mu);
  S()->profile_name = Clean(utf8_name, kFromMaxCp);
}

bool SendTitleSet(const std::string& id) {
  const std::string line = id.empty() ? std::string("{\"event\":\"title_set\",\"id\":null}\n")
                                      : fmt::format("{{\"event\":\"title_set\",\"id\":\"{}\"}}\n", JsonEscapeAscii(id));
  const bool sent = xdr_notice::SendLine(line);
  Log(fmt::format("title_set id={} sent={}", id.empty() ? "none" : JsonEscapeAscii(id), sent ? "true" : "false"));
  if (!sent) AddSystemLine("not connected - title not changed");
  return sent;
}

bool Send(Channel ch, const std::string& utf8_text) {
  const int i = static_cast<int>(ch);
  if (i < 0 || i >= kSendChannels) return false;
  const std::string text = Clean(utf8_text, 200);
  if (text.empty()) return false;
  const long long cid = S()->next_cid.fetch_add(1);
  const std::string line =
      fmt::format("{{\"event\":\"chat_send\",\"ch\":\"{}\",\"text\":\"{}\",\"cid\":{}}}\n", ChannelName(ch), JsonEscapeAscii(text), cid);
  const bool sent = xdr_notice::SendLine(line);
  if (LogText()) {
    Log(fmt::format("send cid={} ch={} sent={} text=\"{}\"", cid, ChannelName(ch), sent ? "true" : "false", text));
  } else {
    Log(fmt::format("send cid={} ch={} sent={} len={}", cid, ChannelName(ch), sent ? "true" : "false", Utf8Count(text)));
  }
  if (!sent) AddSystemLine("not connected - message not sent");
  return sent;
}

void AddSystemLine(const std::string& text) {
  Line l;
  l.ch = Channel::kSystem;
  l.text = Clean(text, kTextMaxCp);
  l.at = xdr_notice::Now();
  {
    std::lock_guard<std::mutex> lock(S()->mu);
    PushLocked(l);
  }
  Notify();
}

bool LogText() {
  static const bool on = [] {
    const char* e = std::getenv("XDR_CHAT_SCRIPT");
    return cvars::xdr_chat_log_text || !cvars::xdr_chat_script.empty() || (e && *e);
  }();
  return on;
}

void Log(const std::string& text) {
  if (S()->log_lines.fetch_add(1) < kLogCap) XELOGI("XDR: chat {}", text);
}

std::vector<uint32_t> Utf8Decode(const std::string& s) {
  std::vector<uint32_t> out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    const uint8_t c = static_cast<uint8_t>(s[i]);
    uint32_t cp;
    int len;
    if (c < 0x80) {
      cp = c;
      len = 1;
    } else if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1F;
      len = 2;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0F;
      len = 3;
    } else if ((c & 0xF8) == 0xF0) {
      cp = c & 0x07;
      len = 4;
    } else {
      out.push_back(0xFFFD);
      ++i;
      continue;
    }
    bool ok = i + len <= s.size();
    for (int k = 1; ok && k < len; ++k) {
      const uint8_t cc = static_cast<uint8_t>(s[i + k]);
      if ((cc & 0xC0) != 0x80) ok = false;
      else cp = (cp << 6) | (cc & 0x3F);
    }
    // overlong forms, surrogates and values above U+10FFFF are invalid too
    if (ok && ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10FFFF ||
               (cp >= 0xD800 && cp <= 0xDFFF))) {
      ok = false;
    }
    if (!ok) {
      out.push_back(0xFFFD);
      ++i;
      continue;
    }
    out.push_back(cp);
    i += len;
  }
  return out;
}

void Utf8Append(std::string* out, uint32_t cp) {
  if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
  if (cp < 0x80) {
    out->push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

size_t Utf8Count(const std::string& s) {
  size_t n = 0;
  for (char c : s) {
    if ((static_cast<uint8_t>(c) & 0xC0) != 0x80) ++n;
  }
  return n;
}

std::string JsonEscapeAscii(const std::string& utf8) {
  std::string out;
  out.reserve(utf8.size() + 8);
  for (uint32_t cp : Utf8Decode(utf8)) {
    if (cp == '"' || cp == '\\') {
      out.push_back('\\');
      out.push_back(static_cast<char>(cp));
    } else if (cp >= 0x20 && cp < 0x7F) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x10000) {
      out += fmt::format("\\u{:04x}", cp);
    } else {
      const uint32_t v = cp - 0x10000;
      out += fmt::format("\\u{:04x}\\u{:04x}", 0xD800 + (v >> 10), 0xDC00 + (v & 0x3FF));
    }
  }
  return out;
}

}  // namespace xdr_chat
}  // namespace xe
