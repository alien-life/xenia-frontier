/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/apps/xlivebase_app.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/xdr_mp.h"      // XeniaDestiny
#include "xenia/kernel/xam/xdr_net.h"     // XeniaDestiny
#include "xenia/kernel/xam/user_profile.h"  // XeniaDestiny (NOTES_R3: own gamertag for XUserFindUsers)
#include "xenia/kernel/xam/xdr_roster.h"  // XeniaDestiny (PLAN_ROSTER)
#include "xenia/kernel/xenumerator.h"

namespace xe {
namespace kernel {
namespace xam {
namespace apps {

XLiveBaseApp::XLiveBaseApp(KernelState* kernel_state)
    : App(kernel_state, 0xFC) {
  // XeniaDestiny (PLAN_MP360 G17): XDR_INVITE_FILE; (PLAN_ROSTER X3): invites over the notice link use the same watcher
  // (with no file it announces only offered invites).
  const bool notice_or_roster = std::getenv("XDR_NOTICE") || std::getenv("XDR_ROSTER_FILE");
  if (!xdr::Config().invite_file.empty() || notice_or_roster) {
    invite_watcher_ = std::make_unique<xdr::mp::InviteWatcher>(
        xdr::Config().invite_file,
        [kernel_state] { kernel_state->BroadcastNotification(0x02000002, 0); });
  }
  // XeniaDestiny (PLAN_ROSTER X1b / X3): XN_FRIENDS_PRESENCE_CHANGED on a new roster, XN_LIVE_INVITE_ACCEPTED on an offer
  xdr::roster::SetPosters([kernel_state] { kernel_state->BroadcastNotification(0x04000001, 0); },
                          [kernel_state] { kernel_state->BroadcastNotification(0x02000002, 0); });
}

XLiveBaseApp::~XLiveBaseApp() { invite_watcher_.reset(); }

// http://mb.mirage.org/bugzilla/xliveless/main.c

X_HRESULT XLiveBaseApp::DispatchMessageSync(uint32_t message,
                                            uint32_t buffer_ptr,
                                            uint32_t buffer_length) {
  // NOTE: buffer_length may be zero or valid.
  auto buffer = memory_->TranslateVirtual(buffer_ptr);
  switch (message) {
    case 0x00058004: {
      // Called on startup, seems to just return a bool in the buffer.
      assert_true(!buffer_length || buffer_length == 4);
      XELOGD("XLiveBaseGetLogonId({:08X})", buffer_ptr);
      xe::store_and_swap<uint32_t>(buffer + 0, 1);  // ?
      return X_E_SUCCESS;
    }
    case 0x00058006: {
      assert_true(!buffer_length || buffer_length == 4);
      XELOGD("XLiveBaseGetNatType({:08X})", buffer_ptr);
      xe::store_and_swap<uint32_t>(buffer + 0, 1);  // XONLINE_NAT_OPEN
      return X_E_SUCCESS;
    }
    case 0x00058007: {
      // Occurs if title calls XOnlineGetServiceInfo, expects dwServiceId
      // and pServiceInfo. pServiceInfo should contain pointer to
      // XONLINE_SERVICE_INFO structure.
      XELOGD("CXLiveLogon::GetServiceInfo({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return 0x80151802;  // ERROR_CONNECTION_INVALID
    }
    case 0x00058020: {
      // XeniaDestiny (PLAN_ROSTER X1, NOTES_R1 R1-5): XFriendsCreateEnumerator. buffer_length is a guest table of 16-byte
      // entries {u32 type, u64 value}; the values (low 32 bits) are guest pointers: +0x08 user, +0x18 start, +0x28 count
      // (dwords in), +0x38 *pcbBuffer and +0x48 *phEnum (out). Answered from the roster (every console signed in to the
      // world) when one is known; else as before.
      if (xdr::roster::Enabled() && buffer_length) {
        auto* table = memory_->TranslateVirtual(buffer_length);
        auto val = [&](uint32_t off) { return static_cast<uint32_t>(xe::load_and_swap<uint64_t>(table + off)); };
        auto in = [&](uint32_t off) -> uint32_t {
          uint32_t p = val(off);
          return p ? xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(p)) : 0;
        };
        uint32_t user = in(0x08), start = in(0x18), count = in(0x28);
        uint32_t pcb = val(0x38), ph = val(0x48);
        uint32_t per = std::max<uint32_t>(1, std::min<uint32_t>(count, xdr::roster::kMaxBuffer / xdr::roster::kFriendSize));
        auto e = object_ref<XStaticUntypedEnumerator>(
            new XStaticUntypedEnumerator(kernel_state_, per, xdr::roster::kFriendSize));
        auto r = e->Initialize(user, 0xFC, 0x58020, 0x58021, 0, 0, nullptr);
        if (XFAILED(r)) return X_E_FAIL;
        auto players = xdr::roster::Snapshot();
        for (size_t i = start; i < players.size() && i < size_t(start) + per; ++i) {
          xdr::roster::WriteFriend(players[i], e->AppendItem());
        }
        if (pcb) xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(pcb), xdr::roster::kFriendSize * per);
        if (ph) xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(ph), e->handle());
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 20) {
          XELOGI("XDR: roster friends enumerate user {} start {} count {} -> {} records", user, start, count,
                 e->item_count());
        }
        return X_E_SUCCESS;
      }
      XELOGD("CXLiveFriends::Enumerate({:08X}, {:08X}) unimplemented",
             buffer_ptr, buffer_length);
      return X_E_FAIL;
    }
    case 0x00050002: {
      // XeniaDestiny (PLAN_ROSTER X2, NOTES_R1 R1-6 / R1-7): XInviteSend = XMsgStartIORequest(0xFC, 0x50002, ov, buf, 0x28).
      // buf+0 -> a header (be32 0x583 at +0), the wire at be32(hdr+0x18), its length at be32(hdr+0x1C):
      // {u32 user, u32 n, n x u64 xuid, u32 cch, cch x UTF-16BE}. Sent to the server as "invite_send".
      if (buffer_ptr && buffer_length >= 4) {
        uint32_t hdr = xe::load_and_swap<uint32_t>(buffer);
        auto* h = hdr ? memory_->TranslateVirtual(hdr) : nullptr;
        if (h && xe::load_and_swap<uint32_t>(h) == 0x583) {
          uint32_t wire = xe::load_and_swap<uint32_t>(h + 0x18), len = xe::load_and_swap<uint32_t>(h + 0x1C);
          std::vector<uint64_t> to;
          std::u16string text;
          if (wire && len <= 0x400 &&
              xdr::roster::ParseInviteWire(memory_->TranslateVirtual(wire), len, &to, &text) &&
              xdr::roster::SendInvite(to, text)) {
            return X_E_SUCCESS;
          }
        }
      }
      XELOGD("XInviteSend({:08X}, {:08X}) not sent", buffer_ptr, buffer_length);
      return X_E_FAIL;
    }
    case 0x00058017: {
      // XeniaDestiny (NOTES_R3 R3-12): the pre-check XUserFindUsers (0x82C77400) makes before its 0x5000E request; a1 ->
      // {u32 0, u32 count*0x18+0xC}. With the roster: success (the title then sends 0x5000E); without: as before.
      if (xdr::roster::Enabled()) return X_E_SUCCESS;
      break;
    }
    case 0x0005000E: {
      // XeniaDestiny (NOTES_R3 R3-12): XUserFindUsers = XMsgStartIORequest(0xFC, 0x5000E, ov, buf, 0x28). buf+0 -> header
      // {u32 0xA03, ..., +0x18 wire, +0x1C wire length, +0x2C results, +0x30 cbResults}; the LE wire lists the XUIDs. Each
      // XUID is answered with its gamertag from the roster (the console's own from its profile); the title's gamertag check
      // (0x831E1EC0) reads results {count, ptr, {u64 xuid, char[16]}}. Without the roster: as before.
      if (!xdr::roster::Enabled() || !buffer_ptr || buffer_length < 4) break;
      uint32_t hdr = xe::load_and_swap<uint32_t>(buffer);
      auto* h = hdr ? memory_->TranslateVirtual(hdr) : nullptr;
      if (!h || xe::load_and_swap<uint32_t>(h) != xdr::roster::kFindUsersRequestId) break;
      uint32_t wire = xe::load_and_swap<uint32_t>(h + 0x18), len = xe::load_and_swap<uint32_t>(h + 0x1C);
      uint32_t results = xe::load_and_swap<uint32_t>(h + 0x2C), cb = xe::load_and_swap<uint32_t>(h + 0x30);
      std::vector<uint64_t> xuids;
      if (!wire || !results || len > 0x1000 || cb > 0x1000 ||
          !xdr::roster::ParseFindUsersWire(memory_->TranslateVirtual(wire), len, &xuids)) {
        break;
      }
      const auto& profile = kernel_state_->user_profile();
      const uint64_t own = xdr::Config().xuid ? xdr::Config().xuid : (profile ? profile->xuid() : 0);
      const std::string own_name = profile ? profile->name() : std::string();
      int n = xdr::roster::WriteFindUsersResponse(
          xuids,
          [&](uint64_t x) { return (own && x == own) ? own_name : xdr::roster::GamertagOf(x); },
          results, memory_->TranslateVirtual(results), cb);
      static std::atomic<int> logged{0};
      if (logged.fetch_add(1) < 20) {
        XELOGI("XDR: roster find_users asked {} first {:016X} -> {} answered (cb {})", xuids.size(), xuids[0], n, cb);
      }
      return n >= 0 ? X_E_SUCCESS : X_E_FAIL;
    }
    case 0x00058023: {
      // XeniaDestiny (PLAN_MP360 G8 / G14, NOTES_W7 W7-1): XInviteGetAcceptedInfo. arg2 is
      // a guest pointer to a table of 16-byte entries {u32 type, u64 value}; entry 1's
      // value (at +0x18) points at the caller's XINVITE_INFO (0x54 bytes). Answered once
      // from XDR_INVITE_FILE, otherwise as before.
      if ((!xdr::Config().invite_file.empty() || xdr::mp::HasOfferedInvite()) && buffer_length) {
        uint8_t info[0x54];
        auto* table = memory_->TranslateVirtual(buffer_length);
        uint32_t out_ptr = static_cast<uint32_t>(xe::load_and_swap<uint64_t>(table + 0x18));
        if (out_ptr && xdr::mp::TakeInvite(info)) {
          std::memcpy(memory_->TranslateVirtual(out_ptr), info, sizeof(info));
          return X_E_SUCCESS;
        }
      }
      XELOGD(
          "CXLiveMessaging::XMessageGameInviteGetAcceptedInfo({:08X}, {:08X}) "
          "unimplemented",
          buffer_ptr, buffer_length);
      return X_E_FAIL;
    }
    case 0x00058046: {
      // Required to be successful for 4D530910 to detect signed-in profile
      // Doesn't seem to set anything in the given buffer, probably only takes
      // input
      XELOGD("XLiveBaseUnk58046({:08X}, {:08X}) unimplemented", buffer_ptr,
             buffer_length);
      return X_E_SUCCESS;
    }
  }
  XELOGE(
      "Unimplemented XLIVEBASE message app={:08X}, msg={:08X}, arg1={:08X}, "
      "arg2={:08X}",
      app_id(), message, buffer_ptr, buffer_length);
  return X_E_FAIL;
}

}  // namespace apps
}  // namespace xam
}  // namespace kernel
}  // namespace xe
