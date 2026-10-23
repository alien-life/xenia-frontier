/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_APU_APU_FLAGS_H_
#define XENIA_APU_APU_FLAGS_H_

#include "xenia/base/cvar.h"
DECLARE_bool(mute)
// XeniaDestiny (AU): how many audio frames (256 samples, 5.33 ms each) the guest may render ahead of the host.
DECLARE_uint32(apu_max_queued_frames)

#endif  // XENIA_APU_APU_FLAGS_H_
