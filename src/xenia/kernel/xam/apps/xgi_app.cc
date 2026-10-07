/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/apps/xgi_app.h"

#include <atomic>
#include <cstring>

#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/kernel/xam/xdr_mp.h"   // XeniaDestiny
#include "xenia/kernel/xam/xdr_net.h"  // XeniaDestiny

namespace xe {
namespace kernel {
namespace xam {
namespace apps {

XgiApp::XgiApp(KernelState* kernel_state) : App(kernel_state, 0xFB) {}

// http://mb.mirage.org/bugzilla/xliveless/main.c

// XeniaDestiny: minimal Xbox Live sessions for a single local console under
// XDR_LIVE=1. Destiny creates a session (flags 0x27) in its activity-session
// state and then calls XSessionModify (0xB0018); upstream fills nothing and
// fails the modify, so the client retries until the state times out (FINDINGS
// X83). XSessionCreate writes an XSESSION_INFO {XNKID session id[8], host
// XNADDR[36] (the console's own title address, as NetDll_XNetGetTitleXnAddr),
// key exchange key[16]} and a nonce; the session-management messages that need
// no answer succeed. Message names follow the xenia-canary netplay fork
// (xgi_app.cc). Logged as xnet events (capped).
namespace {
std::atomic<uint64_t> xdr_session_counter{0};
bool XdrSessionLog() {
  static std::atomic<int> n{0};
  return n.fetch_add(1) < 200;
}
void XdrFillSessionInfo(uint8_t* info, uint64_t session_id) {
  std::memset(info, 0, 0x3C);
  xe::store_and_swap<uint64_t>(info + 0x00, session_id);  // XNKID
  const auto& xc = xdr::Config();
  xe::store_and_swap<uint32_t>(info + 0x08, xc.xnaddr_ip);  // ina
  xe::store_and_swap<uint32_t>(info + 0x0C, xc.xnaddr_ip);  // inaOnline
  xe::store_and_swap<uint16_t>(info + 0x10, 3074);           // wPortOnline
  const uint8_t mac[6] = {0x00, 0x22, 0x48, 0x58, 0x44, 0x52};
  std::memcpy(info + 0x12, mac, 6);                          // abEnet
  for (int i = 0; i < 20; ++i) {
    info[0x18 + i] = static_cast<uint8_t>(0x58 + i);         // abOnline
  }
  if (xc.mp) {  // PLAN_MP360 G1: per-console identity, the same as XNetGetTitleXnAddr
    xdr::mp::DeriveIdentity(xc.xnaddr_ip, info + 0x12, info + 0x18);
  }
  for (int i = 0; i < 16; ++i) {                             // keyExchangeKey
    info[0x2C + i] = static_cast<uint8_t>((session_id >> ((i % 8) * 8)) ^
                                          (0xA5 + i * 7));
    if (xc.xuid_set) {  // PLAN_MP360 G2: the key also depends on the XUID
      info[0x2C + i] ^= static_cast<uint8_t>((xc.xuid >> ((i % 8) * 8)) + i);
    }
  }
}
}  // namespace

X_HRESULT XgiApp::DispatchMessageSync(uint32_t message, uint32_t buffer_ptr,
                                      uint32_t buffer_length) {
  // NOTE: buffer_length may be zero or valid.
  auto buffer = memory_->TranslateVirtual(buffer_ptr);
  switch (message) {
    case 0x000B0006: {
      assert_true(!buffer_length || buffer_length == 24);
      // dword r3 user index
      // dword (unwritten?)
      // qword 0
      // dword r4 context enum
      // dword r5 value
      uint32_t user_index = xe::load_and_swap<uint32_t>(buffer + 0);
      uint32_t context_id = xe::load_and_swap<uint32_t>(buffer + 16);
      uint32_t context_value = xe::load_and_swap<uint32_t>(buffer + 20);
      XELOGD("XGIUserSetContextEx({:08X}, {:08X}, {:08X})", user_index,
             context_id, context_value);
      return X_E_SUCCESS;
    }
    case 0x000B0007: {
      uint32_t user_index = xe::load_and_swap<uint32_t>(buffer + 0);
      uint32_t property_id = xe::load_and_swap<uint32_t>(buffer + 16);
      uint32_t value_size = xe::load_and_swap<uint32_t>(buffer + 20);
      uint32_t value_ptr = xe::load_and_swap<uint32_t>(buffer + 24);
      XELOGD("XGIUserSetPropertyEx({:08X}, {:08X}, {}, {:08X})", user_index,
             property_id, value_size, value_ptr);
      return X_E_SUCCESS;
    }
    case 0x000B0008: {
      assert_true(!buffer_length || buffer_length == 8);
      uint32_t achievement_count = xe::load_and_swap<uint32_t>(buffer + 0);
      uint32_t achievements_ptr = xe::load_and_swap<uint32_t>(buffer + 4);
      XELOGD("XGIUserWriteAchievements({:08X}, {:08X})", achievement_count,
             achievements_ptr);
      return X_E_SUCCESS;
    }
    case 0x000B0010: {
      assert_true(!buffer_length || buffer_length == 28);
      // Sequence:
      // - XamSessionCreateHandle
      // - XamSessionRefObjByHandle
      // - [this]
      // - CloseHandle
      uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      uint32_t flags = xe::load_and_swap<uint32_t>(buffer + 0x4);
      uint32_t num_slots_public = xe::load_and_swap<uint32_t>(buffer + 0x8);
      uint32_t num_slots_private = xe::load_and_swap<uint32_t>(buffer + 0xC);
      uint32_t user_xuid = xe::load_and_swap<uint32_t>(buffer + 0x10);
      uint32_t session_info_ptr = xe::load_and_swap<uint32_t>(buffer + 0x14);
      uint32_t nonce_ptr = xe::load_and_swap<uint32_t>(buffer + 0x18);

      XELOGD(
          "XGISessionCreateImpl({:08X}, {:08X}, {}, {}, {:08X}, {:08X}, "
          "{:08X})",
          session_ptr, flags, num_slots_public, num_slots_private, user_xuid,
          session_info_ptr, nonce_ptr);
      // XeniaDestiny: fill the session info and nonce (see XdrFillSessionInfo).
      // XeniaDestiny (W11, PLAN_MP360 S1): only a HOST session (flags bit 0,
      // XSESSION_CREATE_HOST) gets its XSESSION_INFO generated. A client
      // session (a joiner's, flags 0x26 in the S1 runs) receives the host's
      // XSESSION_INFO {XNKID, host XNADDR, key} from the title (the invite) and
      // the real XAM leaves it untouched; overwriting it with this console's own
      // address made the title's session layer refuse the join ("the host is
      // this machine", reason 1 -> "Unable to join the target player").
      const bool xdr_host_session = (flags & 1) != 0;
      if (xdr::Config().live && !xdr_host_session) {
        if (nonce_ptr) {
          xe::store_and_swap<uint64_t>(memory_->TranslateVirtual(nonce_ptr),
                                       0x4E4F4E4345000000ull ^ flags);
        }
        if (XdrSessionLog()) {
          xdr::Event("xnet", "XSessionCreate")
              .Hex("flags", flags)
              .Num("public_slots", num_slots_public)
              .Num("private_slots", num_slots_private)
              .Hex("client_session_info_kept", session_info_ptr)
              .Emit();
        }
      } else if (xdr::Config().live) {
        // XNKID of an online peer session: top byte 0x00, a per-run counter
        // plus a fixed tag.
        uint64_t sid = 0x0058445200000000ull | ++xdr_session_counter;
        if (xdr::Config().xuid_set) {  // PLAN_MP360 G2: unique per host console
          sid = 0x0058445200000000ull |
                ((xdr::Config().xuid & 0xFFFFull) << 16) |
                (xdr_session_counter.load() & 0xFFFFull);
        }
        uint64_t nonce = 0x4E4F4E4345000000ull ^ (sid * 0x9E3779B97F4A7C15ull);
        if (session_info_ptr) {
          XdrFillSessionInfo(memory_->TranslateVirtual(session_info_ptr), sid);
        }
        if (nonce_ptr) {
          xe::store_and_swap<uint64_t>(memory_->TranslateVirtual(nonce_ptr),
                                       nonce);
        }
        if (XdrSessionLog()) {
          xdr::Event("xnet", "XSessionCreate")
              .Hex("flags", flags)
              .Num("public_slots", num_slots_public)
              .Num("private_slots", num_slots_private)
              .Hex("session_id", sid)
              .Emit();
        }
      }
      return X_E_SUCCESS;
    }
    case 0x000B0011: {
      // TODO(PermaNull): reverse buffer contents.
      XELOGD("XGISessionDelete");
      return X_STATUS_SUCCESS;
    }
    case 0x000B0012: {
      assert_true(buffer_length == 0x14);
      uint32_t session_ptr = xe::load_and_swap<uint32_t>(buffer + 0x0);
      uint32_t user_count = xe::load_and_swap<uint32_t>(buffer + 0x4);
      uint32_t unk_0 = xe::load_and_swap<uint32_t>(buffer + 0x8);
      uint32_t user_index_array = xe::load_and_swap<uint32_t>(buffer + 0xC);
      uint32_t private_slots_array = xe::load_and_swap<uint32_t>(buffer + 0x10);

      assert_zero(unk_0);
      XELOGD("XGISessionJoinLocal({:08X}, {}, {}, {:08X}, {:08X})", session_ptr,
             user_count, unk_0, user_index_array, private_slots_array);
      return X_E_SUCCESS;
    }
    case 0x000B0014: {
      // Gets 584107FB in game.
      // get high score table?
      XELOGD("XGI_unknown");
      return X_STATUS_SUCCESS;
    }
    case 0x000B0015: {
      // send high scores?
      XELOGD("XGI_unknown");
      return X_STATUS_SUCCESS;
    }
    case 0x000B0041: {
      assert_true(!buffer_length || buffer_length == 32);
      // 00000000 2789fecc 00000000 00000000 200491e0 00000000 200491f0 20049340
      uint32_t user_index = xe::load_and_swap<uint32_t>(buffer + 0);
      uint32_t context_ptr = xe::load_and_swap<uint32_t>(buffer + 16);
      auto context =
          context_ptr ? memory_->TranslateVirtual(context_ptr) : nullptr;
      uint32_t context_id =
          context ? xe::load_and_swap<uint32_t>(context + 0) : 0;
      XELOGD("XGIUserGetContext({:08X}, {:08X}{:08X}))", user_index,
             context_ptr, context_id);
      uint32_t value = 0;
      if (context) {
        xe::store_and_swap<uint32_t>(context + 4, value);
      }
      return X_E_FAIL;
    }
    case 0x000B0071: {
      XELOGD("XGI 0x000B0071, unimplemented");
      return X_E_SUCCESS;
    }
    // XeniaDestiny: session messages a single local console can accept as
    // done (names from the netplay fork): 0xB0013 XSessionLeave(Local/Remote),
    // 0xB0018 XSessionModify, 0xB001C XSessionFlushStats, 0xB001D
    // XSessionModifySkill, 0xB0025 XSessionWriteStats, 0xB001F / 0xB0020
    // arbitration-related.
    case 0x000B0013:
    case 0x000B0018:
    case 0x000B001C:
    case 0x000B001D:
    case 0x000B001F:
    case 0x000B0020:
    case 0x000B0025: {
      if (!xdr::Config().live) {
        break;
      }
      if (XdrSessionLog()) {
        xdr::Event("xnet", "XSessionMessage")
            .Hex("msg", message)
            .Num("len", buffer_length)
            .Str("result", "success")
            .Emit();
      }
      return X_E_SUCCESS;
    }
  }
  XELOGE(
      "Unimplemented XGI message app={:08X}, msg={:08X}, arg1={:08X}, "
      "arg2={:08X}",
      app_id(), message, buffer_ptr, buffer_length);
  return X_E_FAIL;
}

}  // namespace apps
}  // namespace xam
}  // namespace kernel
}  // namespace xe
