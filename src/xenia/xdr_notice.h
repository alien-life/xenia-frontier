/**
 * XeniaDestiny: notice client. The server (XeniaDestiny/server/handlers/notice_x360.py) sends
 * "show" and "cancel" lines to this process over TCP; the overlay (app/xdr_notice_overlay.*) draws them.
 *
 * XDR_NOTICE=host:port turns it on (unset = nothing here runs: no thread, no overlay, no log line).
 * The client says hello with the guest's XUID (the same key the server keys its accounts by), so one
 * server can route notices to several players. JSON lines in both directions.
 */
#ifndef XENIA_XDR_NOTICE_H_
#define XENIA_XDR_NOTICE_H_

#include <cstdint>
#include <functional>
#include <string>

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

}  // namespace xdr_notice
}  // namespace xe

#endif  // XENIA_XDR_NOTICE_H_
