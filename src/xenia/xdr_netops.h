/**
 * XeniaDestiny (NETOPS-1, XeniaDestiny/research/netops/NOTES_NETOPS1.md): typed combat ops on the notice link. The server
 * (server/handlers/netops_x360.py) sends them as notice requests; each one runs at the xcall safe point (xdr_xcall::SubmitWork)
 * through the game's own routines or reads, with explicit guards. No op writes an address the server names.
 *
 *   kill_player   the LOCAL player of this console dies through the game's own kill routine (FN_OBJECT_CTX 0x824D4AD0 +
 *                 FN_OBJECT_KILL 0x8273BF20 on the player's vitality component, the path of tools/xops/kill.py, X305): a real death,
 *                 replicated by the game. Source "ambient" (no attacker: the null source) or "self" (the local sim-player).
 *   unit_watch    this console reports the health / shield fractions of the named units (a squad by its wire key, or node handles)
 *                 on threshold crossings, plus their deaths, as "unit_watch" events. Read only. The server sends it to the console
 *                 that simulates the units' bubble (the bubble holder).
 *   unit_unwatch  ends a watch ("*" = all).
 *
 * Nothing here runs without a request: NetopsWatching() is one relaxed atomic load.
 */
#ifndef XENIA_XDR_NETOPS_H_
#define XENIA_XDR_NETOPS_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace xe {
namespace xdr_notice {

// The hello caps of the ops in this file.
constexpr const char* kNetopsCaps = "\"kill_player\",\"unit_watch\"";

// kill_player: -> the reply line (one JSON object + "\n"). Blocks the caller (the notice client thread) up to ~5 s.
std::string NetopsKillPlayer(long long req, const std::string& source);

struct WatchSpec {
  std::string id;
  bool by_squad = false;
  uint32_t bundle = 0;          // the squad's wire key (bundle hash, type, index): the server's squad key, the slot record's reference
  int type = 1;
  int index = -1;
  std::vector<uint32_t> nodes;  // or node handles
  std::vector<double> thresholds;
  bool shield = false;          // report shield crossings too
  double ttl_s = 600;
  int poll_ms = 200;
};
// unit_watch / unit_unwatch: -> the reply line.
std::string NetopsWatch(long long req, const WatchSpec& spec);
std::string NetopsUnwatch(long long req, const std::string& id);
// True while a watch is armed (one relaxed load).
bool NetopsWatching();
// Called by the notice client's read loop; polls the watched units when due and sends the events through `send`.
void NetopsTick(const std::function<bool(const std::string&)>& send);
// The link closed: every watch ends.
void NetopsReset();

}  // namespace xdr_notice
}  // namespace xe

#endif  // XENIA_XDR_NETOPS_H_
