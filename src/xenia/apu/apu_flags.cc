/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/apu/apu_flags.h"

DEFINE_bool(mute, false, "Mutes all audio output.", "APU")
// XeniaDestiny (AU): Canary's apu_max_queued_frames (range 4-64). Each frame is 256 samples at 48 kHz = 5.33 ms; the guest renders
// ahead until this many frames wait for the host, so it is the audio latency Xenia adds (64 = 341 ms, upstream's fixed value).
DEFINE_uint32(apu_max_queued_frames, 64,
              "Maximum audio frames (5.33 ms each) the guest may queue ahead of the host. Lower = less audio delay, too low = "
              "crackle when the guest's audio thread stalls. Range 4-64; 64 = upstream.",
              "APU")
