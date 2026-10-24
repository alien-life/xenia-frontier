/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2014 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/register_file.h"

#include <cstring>

#include "xenia/base/math.h"

namespace xe {
namespace gpu {

RegisterFile::RegisterFile() { std::memset(values, 0, sizeof(values)); }

const RegisterInfo* RegisterFile::GetRegisterInfo(uint32_t index) {
  switch (index) {
#define XE_GPU_REGISTER(index, type, name) \
  case index: {                            \
    static const RegisterInfo reg_info = { \
        RegisterInfo::Type::type,          \
        #name,                             \
    };                                     \
    return &reg_info;                      \
  }
#include "xenia/gpu/register_table.inc"
#undef XE_GPU_REGISTER
    default:
      return nullptr;
  }
}

// XeniaDestiny (DP-1): the registers of register_table.inc as a bit table,
// built at compile time.
namespace {
struct XdrKnownRegisters {
  uint64_t bits[(RegisterFile::kRegisterCount + 63) / 64] = {};
  constexpr XdrKnownRegisters() {
#define XE_GPU_REGISTER(index, type, name)       \
  if ((index) < RegisterFile::kRegisterCount) {  \
    bits[(index) >> 6] |= uint64_t(1) << ((index) & 63); \
  }
#include "xenia/gpu/register_table.inc"
#undef XE_GPU_REGISTER
  }
};
constexpr XdrKnownRegisters xdr_known_registers;
}  // namespace

bool RegisterFile::IsKnownRegister(uint32_t index) {
  return index < kRegisterCount &&
         ((xdr_known_registers.bits[index >> 6] >> (index & 63)) & 1);
}

}  //  namespace gpu
}  //  namespace xe
