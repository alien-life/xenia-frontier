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
 * NETOPS-2 (research/netops/NOTES_NETOPS2.md):
 *   unit_set      on the named units: immunity (their vitality definition's damage scale 0, optionally except damage types: the game's
 *                 own damage_scale 0x82413D70 reads it per hit), health scale (the component's max-health scale +0x2B0), health /
 *                 shield / stagger values set through the game's own vitality-change path (the steps of FN_OBJECT_KILL with a chosen row
 *                 and value), restore. Every change is remembered and undone by "restore" and when the link closes.
 *   unit_watch "hits": true   also reports the hits on the watched units (damage type, flags, attacker id, local attacker): a hook at
 *                 damage_scale's entry, installed (code write + JIT invalidation) only while such a watch is armed.
 *
 * Nothing here runs without a request: NetopsWatching() is one relaxed atomic load.
 */
#ifndef XENIA_XDR_NETOPS_H_
#define XENIA_XDR_NETOPS_H_

#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace xe {
namespace xdr_notice {

// The hello caps of the ops in this file.
constexpr const char* kNetopsCaps = "\"kill_player\",\"unit_watch\",\"unit_set\",\"unit_hits\"";  // XeniaDestiny (NETOPS-2): + unit_set, unit_hits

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
  bool hits = false;            // XeniaDestiny (NETOPS-2): report hits on the units (needs the damage_scale hook)
  bool hits_only = false;       // only hits (no health / death events: a non-holder console that may compute a shooter's hits)
};
// unit_watch / unit_unwatch: -> the reply line.
std::string NetopsWatch(long long req, const WatchSpec& spec);
std::string NetopsUnwatch(long long req, const std::string& id);
// XeniaDestiny (NETOPS-2): unit_set
struct UnitSetSpec {
  bool by_squad = false;
  uint32_t bundle = 0;
  int type = 1;
  int index = -1;
  std::vector<uint32_t> nodes;
  int immune = -1;                 // -1 unchanged, 0 off (restore the definition), 1 on
  std::vector<int> except_types;   // damage types (0..31) that still hurt while immune
  std::vector<int> kinds;          // vitality row kinds the immunity covers (default 0, 1, 2: health and shields)
  double health_scale = NAN;       // x the unit's max health as it was before the first scale (0.05..20); 1 = back
  double health = NAN;             // set the health fraction (0.01..1) through the game's vitality-change path
  double shield = NAN;             // set every shield row's fraction (0..1), same path
  bool stagger = false;            // the stagger row (kind 3, smallest base) to 0, same path
  uint32_t stagger_row = 0;        // or the row by its name hash
  bool restore = false;            // undo every change made to these units (definition, scale)
};
std::string NetopsUnitSet(long long req, const UnitSetSpec& spec);
// True while a watch is armed (one relaxed load).
bool NetopsWatching();
// Called by the notice client's read loop; polls the watched units when due and sends the events through `send`.
void NetopsTick(const std::function<bool(const std::string&)>& send);
// The link closed: every watch ends.
void NetopsReset();

}  // namespace xdr_notice
}  // namespace xe

#endif  // XENIA_XDR_NETOPS_H_
