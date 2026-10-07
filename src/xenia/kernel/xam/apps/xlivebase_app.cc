/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/apps/xlivebase_app.h"

#include <cstring>

#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/kernel/xam/xdr_mp.h"   // XeniaDestiny
#include "xenia/kernel/xam/xdr_net.h"  // XeniaDestiny

namespace xe {
namespace kernel {
namespace xam {
namespace apps {

XLiveBaseApp::XLiveBaseApp(KernelState* kernel_state)
    : App(kernel_state, 0xFC) {
  if (!xdr::Config().invite_file.empty()) {  // XeniaDestiny (PLAN_MP360 G17)
    invite_watcher_ = std::make_unique<xdr::mp::InviteWatcher>(
        xdr::Config().invite_file,
        [kernel_state] { kernel_state->BroadcastNotification(0x02000002, 0); });
  }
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
      // 0x00058004 is called right before this.
      // We should create a XamEnumerate-able empty list here, but I'm not
      // sure of the format.
      // buffer_length seems to be the same ptr sent to 0x00058004.
      XELOGD("CXLiveFriends::Enumerate({:08X}, {:08X}) unimplemented",
             buffer_ptr, buffer_length);
      return X_E_FAIL;
    }
    case 0x00058023: {
      // XeniaDestiny (PLAN_MP360 G8 / G14, NOTES_W7 W7-1): XInviteGetAcceptedInfo. arg2 is
      // a guest pointer to a table of 16-byte entries {u32 type, u64 value}; entry 1's
      // value (at +0x18) points at the caller's XINVITE_INFO (0x54 bytes). Answered once
      // from XDR_INVITE_FILE, otherwise as before.
      if (!xdr::Config().invite_file.empty() && buffer_length) {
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
