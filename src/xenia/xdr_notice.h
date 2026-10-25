/**
 * XeniaDestiny: notice client. The server (XeniaDestiny/server/handlers/notice_x360.py) sends
 * "show" and "cancel" lines to this process over TCP; the overlay (app/xdr_notice_overlay.*) draws them.
 *
 * XDR_NOTICE=host:port turns it on (unset = nothing here runs: no thread, no overlay, no log line).
 * The client says hello with the guest's XUID (the same key the server keys its accounts by), so one
 * server can route notices to several players. JSON lines in both directions.
 *
 * PT5-E (protocol v2, research/playtest/PLAN_PT5.md section PT5-E): the hello says "v": 2 and the caps
 * ["markers", "prompt", "ghost_light"]. Server -> Xenia: "markers" (world-anchored beacons, replaced on each
 * message, expire after ttl_s), "prompt" / "prompt_clear" (a hold-to-confirm prompt), "ghost_light" (a request:
 * the Ghost light box table, answered with a "reply"). Xenia -> server: "event": "prompt_done" once per prompt id
 * when the local pad's X is held for the prompt's hold_ms.
 */
#ifndef XENIA_XDR_NOTICE_H_
#define XENIA_XDR_NOTICE_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace xe {
namespace xdr_notice {

// The notice on screen (or fading). Times are seconds on Now()'s clock.
struct Notice {
  bool visible = false;      // a show arrived and no cancel has ended it
  uint64_t serial = 0;       // bumps on every show and cancel
  std::string id;
  std::string title;
  std::string sub;
  std::string style;         // "" / "default", "cancel", ...
  double countdown_s = -1;   // < 0: no countdown; else the digits count down from this from shown_at
  double ttl_s = 0;          // 0: until cancelled; else the notice fades in its last 0.45 s
  double shown_at = 0;       // receipt time
  double cancelled_at = -1;  // >= 0: a cancel arrived at this time (the overlay fades it out)
};

// XDR_NOTICE is set and parses as host:port.
bool Enabled();
// Starts / stops the client thread (no-op when not enabled).
void Start();
void Stop();
// The XUID to say hello with; the thread waits until it is non-zero.
void SetPlayer(uint64_t xuid);
// Called on the client thread after each show / cancel (the overlay posts to the UI thread). nullptr to clear.
void SetOnChange(std::function<void()> fn);
// Copies the current notice. false when there is none.
bool Snapshot(Notice* out);
// Seconds on the client's clock (steady).
double Now();

// PT5-E: one beacon of a "markers" message. pos is the world position (x, y, z); kind "entry" / "exit" / other.
struct Marker {
  std::string id;
  std::string label;
  std::string sub;
  std::string kind;
  double pos[3] = {0, 0, 0};
};
// Copies the markers that have not expired (the set of the last "markers" message). false when there are none.
bool SnapshotMarkers(std::vector<Marker>* out);

// PT5-E: the prompt on screen ("prompt" until "prompt_clear", a ttl, or the next prompt). `enabled` false: drawn greyed, no hold.
struct Prompt {
  bool visible = false;
  uint64_t serial = 0;       // bumps on every "prompt" and "prompt_clear"
  std::string id;
  std::string text;
  std::string sub;           // e.g. "HOLD [X]" (the "[X]" is drawn as a button glyph); or "REQUIRES LEVEL 8" when disabled
  bool enabled = true;
  double hold_ms = 1000;
  double shown_at = 0;
  double expires_at = 0;     // 0: no ttl (until cleared)
};
// Copies the prompt when it is visible (not cleared, not expired). false otherwise.
bool SnapshotPrompt(Prompt* out);

// PT5-E: sends one JSON line (a complete object ending in "\n") to the server over the live link. Called on the UI thread when a
// hold completes. false when no link is up (the event is lost; the server re-sends the prompt while the player stays in range).
bool SendLine(const std::string& line);

// PLAN_ROSTER: lines of a type this client does not handle go to `fn` (the app wires the kernel's roster: "roster", "invite");
// `caps` are added to the hello. Set before Start(). fn returns true when it consumed the line.
void SetExtraHandler(std::function<bool(const std::string& type, const std::string& line)> fn, std::vector<std::string> caps);

// XeniaDestiny (CHAT-C): the client's JSON reader for the app-wired handlers (the chat's nested "chat_state" / "chat_history").
// Strings are UTF-8: \uXXXX escapes (surrogate pairs included) are decoded; a lone surrogate or \u0000 becomes U+FFFD.
struct JsonValue {
  enum Kind { kNull, kBool, kNum, kStr, kArr, kObj } kind = kNull;
  bool b = false;
  double n = 0;
  std::string s;
  std::vector<std::string> keys;  // kObj: keys[i] -> vals[i]
  std::vector<JsonValue> vals;    // kObj values, or kArr items
  const JsonValue* Get(const char* k) const {
    for (size_t i = 0; i < keys.size(); ++i) {
      if (keys[i] == k) return &vals[i];
    }
    return nullptr;
  }
};
// One JSON object (the whole line); false when the line is not one. Depth-limited.
bool ParseJson(const std::string& line, JsonValue* out);
// XeniaDestiny (CHAT-C): the link to the server is up (a hello was sent and the connection has not closed).
bool LinkUp();

}  // namespace xdr_notice
}  // namespace xe

#endif  // XENIA_XDR_NOTICE_H_
