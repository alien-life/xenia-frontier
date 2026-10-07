/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/kernel/xam/xdr_net.h"  // XeniaDestiny
#include "xenia/xbox.h"

#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#endif

#include "third_party/fmt/include/fmt/format.h"

namespace xe {
namespace kernel {
namespace xam {

// https://github.com/LestaD/SourceEngine2007/blob/master/se2007/engine/xboxsystem.cpp#L518
uint32_t xeXamEnumerate(uint32_t handle, uint32_t flags, lpvoid_t buffer_ptr,
                        uint32_t buffer_size, uint32_t* items_returned,
                        uint32_t overlapped_ptr) {
  assert_true(flags == 0);

  auto e = kernel_state()->object_table()->LookupObject<XEnumerator>(handle);
  if (!e) {
    return X_ERROR_INVALID_HANDLE;
  }

  auto run = [e, buffer_ptr](uint32_t& extended_error,
                             uint32_t& length) -> X_RESULT {
    X_RESULT result;
    uint32_t item_count = 0;
    if (!buffer_ptr) {
      result = X_ERROR_INVALID_PARAMETER;
    } else {
      result = e->WriteItems(buffer_ptr.guest_address(),
                             buffer_ptr.as<uint8_t*>(), &item_count);
    }
    extended_error = X_HRESULT_FROM_WIN32(result);
    length = item_count;
    return result;
  };

  if (items_returned) {
    assert_true(!overlapped_ptr);
    uint32_t extended_error;
    uint32_t item_count;
    X_RESULT result = run(extended_error, item_count);
    *items_returned = result == X_ERROR_SUCCESS ? item_count : 0;
    return result;
  } else if (overlapped_ptr) {
    assert_true(!items_returned);
    kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
    return X_ERROR_IO_PENDING;
  } else {
    assert_always();
    return X_ERROR_INVALID_PARAMETER;
  }
}

dword_result_t XamEnumerate_entry(dword_t handle, dword_t flags,
                                  lpvoid_t buffer, dword_t buffer_length,
                                  lpdword_t items_returned,
                                  pointer_t<XAM_OVERLAPPED> overlapped) {
  uint32_t dummy;
  auto result = xeXamEnumerate(handle, flags, buffer, buffer_length,
                               !overlapped ? &dummy : nullptr, overlapped);
  if (!overlapped && items_returned) {
    *items_returned = dummy;
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamEnumerate, kNone, kImplemented);

// XeniaDestiny: title-server (LSP) enumeration, XTitleServerCreateEnumerator
// (app 0xFC, open 0x58039 / close 0x5803A, Destiny 0x82C777E4). Items are
// XTITLE_SERVER_INFO {in_addr inaServer; DWORD dwFlags; char szServerInfo[200]}
// built from XDR_LSP_SERVERS (only with XDR_LIVE=1). Other messages keep
// upstream's INVALID_PARAMETER.
dword_result_t XamCreateEnumeratorHandle_entry(
    dword_t user_index, dword_t app_id, dword_t open_message,
    dword_t close_message, dword_t extra_size, dword_t item_count,
    dword_t flags, lpdword_t out_handle) {
  if (open_message == 0x58039 && xdr::Config().live && out_handle) {
    constexpr size_t kItemSize = 0xD0;
    auto e = object_ref<XStaticUntypedEnumerator>(new XStaticUntypedEnumerator(
        kernel_state(), std::max<uint32_t>(1, item_count), kItemSize));
    auto result = e->Initialize(user_index, app_id, open_message,
                                close_message, flags, extra_size, nullptr);
    if (XFAILED(result)) {
      return result;
    }
    for (const auto& srv : xdr::Config().lsp) {
      uint8_t* item = e->AppendItem();
      std::memset(item, 0, kItemSize);
      xe::store_and_swap<uint32_t>(item + 0, srv.ip);
      xe::store_and_swap<uint32_t>(item + 4, 0);
      std::memcpy(item + 8, srv.info.data(), std::min<size_t>(srv.info.size(), 199));
    }
    xdr::Event("xnet", "XTitleServerEnumerate")
        .Hex("open_message", open_message)
        .Num("max_items", item_count)
        .Num("extra_size", extra_size)
        .Num("items", static_cast<int64_t>(e->item_count()))
        .Str("first", xdr::Config().lsp.empty()
                          ? ""
                          : xdr::IpToString(xdr::Config().lsp[0].ip) + " " +
                                xdr::Config().lsp[0].info)
        .Emit();
    *out_handle = e->handle();
    return X_ERROR_SUCCESS;
  }
  xdr::Event("xnet", "XamCreateEnumeratorHandle")
      .Hex("app_id", app_id)
      .Hex("open_message", open_message)
      .Str("result", "INVALID_PARAMETER")
      .Emit();
  return X_ERROR_INVALID_PARAMETER;
}
DECLARE_XAM_EXPORT1(XamCreateEnumeratorHandle, kNone, kStub);

dword_result_t XamGetPrivateEnumStructureFromHandle_entry(
    dword_t handle, lpdword_t out_object_ptr) {
  auto e = kernel_state()->object_table()->LookupObject<XEnumerator>(handle);
  if (!e) {
    return X_STATUS_INVALID_HANDLE;
  }

  // Caller takes the reference.
  // It's released in ObDereferenceObject.
  e->RetainHandle();

  if (out_object_ptr.guest_address()) {
    *out_object_ptr = e->guest_object();
  }

  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetPrivateEnumStructureFromHandle, kNone, kStub);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Enum);
