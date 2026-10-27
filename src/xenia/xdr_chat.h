/**
 * XeniaDestiny (CHAT-C, research/chat/PLAN_CHAT.md CH-2): the in-game text chat, core (no UI). Lines travel on the notice link
 * (xdr_notice.h): this module chains behind the app's extra handler, adds the hello cap "chat", keeps a ring of the last 200
 * lines and the channel state, and sends the player's lines. The overlay (app/xdr_chat_overlay.*) draws and edits.
 *
 * On only when XDR_NOTICE is set AND --xdr_chat (default true). Otherwise nothing here runs and the hello is unchanged.
 *
 * Wire (cap "chat"; identical to the server's contract):
 *   Xenia -> server:  {"event":"chat_send","ch":"instance"|"fireteam"|"global","text":"...","cid":N}
 *   server -> Xenia:  {"type":"chat","id":N,"ch":"instance"|"fireteam"|"global"|"server","from":"..","from_x":"..","text":"..","t":N}
 *                     {"type":"chat_ack","cid":N,"ok":false,"why":"muted"|"rate"|"empty"|"no_channel"|"off","msg":".."}
 *                     {"type":"chat_state","ch":{"instance":{"n":N,"label":".."},"fireteam":{"n":N},"global":{"n":N}}}
 *                     {"type":"chat_history","lines":[<chat objects>]}
 * CMD-2 (cap "titles", research/chat/PLAN_CHATCMD.md section 4): a player line may carry "title":"CROTA BREAKER","title_rgb":[r,g,b]
 * (the sender's equipped title; the overlay draws "[TITLE] name" in its colour), and
 *   server -> Xenia:  {"type":"titles","have":[{"id","name","rgb"}],"all":[{"id","name","rgb"}],"equipped":id|null}  (the picker's list)
 *   Xenia -> server:  {"event":"title_set","id":id|null}  (answered with a fresh "titles" line)
 * Text is UTF-8 inside; the client sends non-ASCII as \uXXXX escapes (surrogate pairs above the BMP).
 */
#ifndef XENIA_XDR_CHAT_H_
#define XENIA_XDR_CHAT_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace xe {
namespace xdr_chat {

enum class Channel : uint8_t {
  kInstance = 0,
  kFireteam = 1,
  kGlobal = 2,
  kServer = 3,  // a line the server itself wrote (gold)
  kSystem = 4,  // a local note: a refusal (chat_ack), "not connected" (grey)
};
constexpr int kSendChannels = 3;  // instance, fireteam, global: the ones Tab cycles through

const char* ChannelName(Channel ch);  // "instance", "fireteam", "global", "server", "chat"

struct Line {
  uint64_t seq = 0;      // local, increasing
  int64_t id = -1;       // the server's sequence (-1: a local line)
  Channel ch = Channel::kSystem;
  std::string from;      // the gamertag (empty for server / system lines)
  std::string from_x;    // 16 hex XUID
  std::string text;      // UTF-8, cleaned (no control or bidi characters)
  double at = 0;         // receipt time on xdr_notice::Now()'s clock; history lines get a time long past (no idle pop-up)
  // XeniaDestiny (CMD-2): the sender's equipped title (empty: none) and its colour
  std::string title;
  uint8_t title_rgb[3] = {238, 238, 238};
};

// XeniaDestiny (CMD-2): one title of a "titles" push.
struct Title {
  std::string id;        // e.g. "crota_breaker"
  std::string name;      // e.g. "CROTA BREAKER"
  uint8_t rgb[3] = {238, 238, 238};
};
// XeniaDestiny (CMD-2): the last "titles" push (the picker's list).
struct Titles {
  bool known = false;      // a "titles" line arrived on this process (else /title goes to the server as a line)
  std::vector<Title> have;  // earned, in the server's order
  std::vector<Title> all;   // every title the world knows (the picker greys the ones not in `have`)
  std::string equipped;    // the worn title's id (empty: none)
  std::string self_name;   // the player's own name for the preview (the push's "name", else the profile's gamertag)
};

struct ChannelInfo {
  int n = -1;            // members who can read the channel (-1: not known yet)
  std::string label;     // e.g. the instance's name (may be empty)
};

// --xdr_chat and XDR_NOTICE are both on. Constant for the process.
bool Enabled();
// The hello caps this module adds ("chat", "titles").
std::vector<std::string> Caps();
// A notice line the client did not handle itself: the chat* types are taken here (any thread). True when consumed.
bool HandleNoticeLine(const std::string& type, const std::string& line);

// Called on the notice client thread (or the caller's thread for local lines) after the ring or the channel state changed.
void SetOnChange(std::function<void()> fn);
// Bumps on every change of the ring or the channel state.
uint64_t Serial();
// The last `max` lines (oldest first).
std::vector<Line> Snapshot(size_t max);
ChannelInfo Info(Channel ch);
// XeniaDestiny (CMD-2): a copy of the last "titles" push.
Titles TitlesSnapshot();
// XeniaDestiny (CMD-2): the profile's gamertag, the picker's name preview when the push names none (UI thread, at start).
void SetSelfName(const std::string& utf8_name);
// XeniaDestiny (CMD-2): UI thread: {"event":"title_set","id":id|null} (empty id: none). False when the link is down (a grey note).
bool SendTitleSet(const std::string& id);

// UI thread: sends one line to the server. Trims spaces, refuses an empty line (false, nothing sent). When the link is down, a
// grey "not connected" line is added and false returned (the caller keeps the draft).
bool Send(Channel ch, const std::string& utf8_text);
// A grey local line ("[chat] <text>").
void AddSystemLine(const std::string& text);

// The test hook (XDR_CHAT_SCRIPT / --xdr_chat_script) or --xdr_chat_log_text is on: the log may carry the chat text.
bool LogText();
// "XDR: chat <text>" (capped per process).
void Log(const std::string& text);

// UTF-8 helpers (also used by the overlay).
std::vector<uint32_t> Utf8Decode(const std::string& s);  // invalid bytes -> U+FFFD
void Utf8Append(std::string* out, uint32_t cp);
size_t Utf8Count(const std::string& s);
// A JSON string body (no quotes): ASCII only, \" \\ \uXXXX for control and non-ASCII characters (surrogate pairs above the BMP).
std::string JsonEscapeAscii(const std::string& utf8);

}  // namespace xdr_chat
}  // namespace xe

#endif  // XENIA_XDR_CHAT_H_
