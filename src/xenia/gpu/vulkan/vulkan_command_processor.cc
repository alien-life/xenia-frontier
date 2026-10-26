/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/vulkan/vulkan_command_processor.h"
#include "xenia/gpu/vulkan/xdr_frame_stats.h"  // XeniaDestiny (SC-B)
#include "xenia/gpu/vulkan/xdr_vram_stats.h"  // XeniaDestiny (XTC-FPS)
#include "xenia/gpu/xdr_shader_hook.h"  // XeniaDestiny (SC-B)
#include "xenia/apu/xdr_audio_diag.h"  // XeniaDestiny (AU2): end-to-end audio probe (XDR_AUDIO_DIAG only)

#include <algorithm>
#include <chrono>  // XeniaDestiny
#include <cmath>  // XeniaDestiny: GFX-V vsdiag (ldexp, fabs)
#include <cstdio>  // XeniaDestiny
#include <cstdlib>  // XeniaDestiny
#include <array>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <tuple>
#include <utility>

#include "xenia/base/assert.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/clock.h"  // XeniaDestiny: frame hitch log
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/profiling.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/shader.h"
#include "xenia/gpu/spirv_shader_translator.h"
#include "xenia/gpu/texture_info.h"  // XeniaDestiny: scaled rbk texel size
#include "xenia/gpu/vulkan/vulkan_pipeline_cache.h"
#include "xenia/gpu/vulkan/vulkan_render_target_cache.h"
#include "xenia/gpu/vulkan/vulkan_shader.h"
#include "xenia/gpu/vulkan/vulkan_shared_memory.h"
#include "xenia/gpu/xenos.h"
#include "xenia/ui/vulkan/vulkan_presenter.h"
#include "xenia/ui/vulkan/vulkan_util.h"

// XeniaDestiny (SP2): the draw resolution scale is reduced to what the GPU's
// video memory holds. Destiny measured on Vulkan (FINDINGS X602 / NOTES_E1):
// Xenia's own VRAM 2.15 / 5.2 / 9.6 GB at 1x / 2x / 3x, about 0.93 GB per
// extra unit of scale area. At 3x on an 8 GB card the render targets failed
// to be created (the 2026-10-20 Windows "4K is broken" report, NOTES_SP2).
DEFINE_bool(xdr_draw_scale_vram_clamp, true,
            "XeniaDestiny: reduce draw_resolution_scale_x/y until the estimate "
            "xdr_draw_scale_vram_base_mb + xdr_draw_scale_vram_per_area_mb * "
            "(x * y - 1) fits in the largest device-local Vulkan memory heap.",
            "GPU");
DEFINE_uint32(xdr_draw_scale_vram_base_mb, 2650,
              "XeniaDestiny: estimated video memory at draw resolution scale "
              "1x, including about 500 MB for the desktop and other programs.",
              "GPU");
DEFINE_uint32(xdr_draw_scale_vram_per_area_mb, 930,
              "XeniaDestiny: estimated extra video memory per extra unit of "
              "draw resolution scale area (2x2 = 3 units, 3x3 = 8 units).",
              "GPU");
// XeniaDestiny (XTC-FPS, research/playtest/pt_20261025/NOTES_XTC_FPS.md)
DEFINE_uint32(xdr_vram_log, 0,
              "XeniaDestiny: every that many frames, log the video memory in "
              "use (\"XDR: vram\": the driver's per-heap usage / budget with "
              "VK_EXT_memory_budget, host render targets, the texture cache, "
              "the scaled resolve memory); 0 = off.",
              "GPU");
// XeniaDestiny (VRAM-1, research/perf/NOTES_VRAM1.md)
DEFINE_bool(xdr_vram_trim, true,
            "XeniaDestiny: free the host render targets and the sparse scaled "
            "resolve heaps that were not used for xdr_vram_trim_idle_frames "
            "frames (and own no EDRAM / scaled resolve data), checked every "
            "300 frames, without waiting for the GPU. Otherwise they are kept "
            "for the whole session and video memory grows with every new "
            "scene. false = upstream.",
            "GPU");
DEFINE_uint32(xdr_vram_trim_idle_frames, 1800,
              "XeniaDestiny: frames (1800 = 60 s at 30 fps) a render target or "
              "scaled resolve heap must be unused before xdr_vram_trim frees "
              "it.",
              "GPU");
DEFINE_uint32(xdr_vram_report_frames, 9000,
              "XeniaDestiny: without xdr_vram_log, one \"XDR: vram\" line every "
              "that many frames (9000 = 5 min at 30 fps; at most 100 lines), and "
              "a line when this process crosses the driver's video memory "
              "budget (at most 20). 0 = off.",
              "GPU");
DEFINE_uint32(xdr_vram_prune_pct, 0,
              "XeniaDestiny: with xdr_vram_trim, when this process uses more "
              "than this percentage of a device-local heap's budget "
              "(VK_EXT_memory_budget), the idle time for freeing drops to 90 "
              "frames. 0 = off.",
              "GPU");
DEFINE_uint32(xdr_rt_cache_limit_mb, 0,
              "XeniaDestiny: with xdr_vram_trim, the same when the host render "
              "targets hold more than this many MB. 0 = off.",
              "GPU");
// XeniaDestiny (VRAM-2): a trimmed render target that the game binds again is
// created again, and every framebuffer after a trim; on a card with room that
// is churn for nothing (staging 2026-10-26: 54 of 54 trimmed RTs re-created on
// 12 GB, the user felt more micro-stutter).
DEFINE_uint32(xdr_vram_trim_min_pct, 70,
              "XeniaDestiny: with xdr_vram_trim, the idle trim runs only while "
              "this process uses more than this percentage of the device-local "
              "heaps' budget (VK_EXT_memory_budget), or the render targets "
              "exceed xdr_rt_cache_limit_mb. 0 = always. Without "
              "VK_EXT_memory_budget the trim always runs.",
              "GPU");
DEFINE_uint32(xdr_frame_stats_frames, 9000,
              "XeniaDestiny: every that many frames (9000 = 5 min at 30 fps; at "
              "most 100 lines) one \"XDR: frames\" line with the guest swap "
              "intervals of the period: p50 / p95 / p99 / max and the counts at "
              "40 / 50 / 100 ms or more (the micro-stutter below the 50 ms hitch "
              "log). 0 = off.",
              "GPU");
// XeniaDestiny (DP-2)
DEFINE_uint32(xdr_replay_stats, 0,
              "XeniaDestiny: every that many frames, log the deferred command "
              "replay's cost on the GPU command thread and the replay thread "
              "(\"XDR: replay\"); 0 = off.",
              "GPU");

namespace xe {
namespace gpu {
namespace vulkan {

// Generated with `xb buildshaders`.
namespace shaders {
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/apply_gamma_pwl_fxaa_luma_ps.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/apply_gamma_pwl_ps.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/apply_gamma_table_fxaa_luma_ps.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/apply_gamma_table_ps.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/fullscreen_cw_vs.h"
}  // namespace shaders

// XeniaDestiny: vertex fetch range diagnostic, env XDR_VTXDIAG=<cap of detail
// lines> (default 0 = off, zero cost). For every draw it scans the guest
// indices (CPU side), applies VGT_INDX_OFFSET and the 24-bit mask, and checks
// (1) indices outside VGT_MIN_VTX_INDX...VGT_MAX_VTX_INDX, (2) vertex fetches
// (index operand r0.x) past the end of the fetch constant's buffer, without
// and with the guest clamp - only that range is uploaded to the shared
// memory, so a fetch past it reads stale data on the host, (3) 0xFFFF 16-bit
// indices without primitive reset, (4) float16 vertex components with the
// exponent 31 (finite on the Xenos, Inf / NaN in the host's unpacking).
// A summary line every 300 frames.
namespace {
uint32_t XdrVtxDiagCap() { return XdrGpu().vtx_diag; }

uint32_t XdrVertexFormatWords(xenos::VertexFormat format) {
  switch (format) {
    case xenos::VertexFormat::k_16_16_16_16:
    case xenos::VertexFormat::k_16_16_16_16_FLOAT:
    case xenos::VertexFormat::k_32_32:
    case xenos::VertexFormat::k_32_32_FLOAT:
      return 2;
    case xenos::VertexFormat::k_32_32_32_FLOAT:
      return 3;
    case xenos::VertexFormat::k_32_32_32_32:
    case xenos::VertexFormat::k_32_32_32_32_FLOAT:
      return 4;
    default:
      return 1;
  }
}

void XdrVertexDiag(const RegisterFile& regs, const Memory& memory,
                   const Shader& vs, uint64_t ps_hash, bool indexed,
                   uint32_t ib_base, size_t ib_length, bool ib32,
                   xenos::Endian ib_endian, uint32_t index_count) {
  uint32_t cap = XdrVtxDiagCap();
  if (!cap) {
    return;
  }
  static uint64_t st_draws = 0, st_outside = 0, st_oob = 0, st_oob_clamped = 0,
                  st_oob_indexed = 0,
                  st_ffff = 0, st_f16ext_draws = 0, st_f16ext_values = 0,
                  st_next_frame = 0;
  static uint32_t st_lines = 0;
  uint64_t frame = XdrGpu().frame;
  if (frame >= st_next_frame) {
    if (st_next_frame) {
      XELOGI(
          "XDR: vtxdiag summary frame {} draws {} outside_minmax {} "
          "oob {} oob_even_clamped {} oob_indexed {} ffff_noreset {} "
          "f16ext_draws {} f16ext_values {}",
          frame, st_draws, st_outside, st_oob, st_oob_clamped, st_oob_indexed,
          st_ffff,
          st_f16ext_draws, st_f16ext_values);
    }
    st_next_frame = frame + 300;
  }
  if (!index_count) {
    return;
  }
  ++st_draws;
  uint32_t draw_index = XdrGpu().draw_index - 1;
  uint32_t offset = regs.Get<reg::VGT_INDX_OFFSET>().indx_offset;
  uint32_t vgt_min = regs.Get<reg::VGT_MIN_VTX_INDX>().min_indx;
  uint32_t vgt_max = regs.Get<reg::VGT_MAX_VTX_INDX>().max_indx;
  bool reset = regs.Get<reg::PA_SU_SC_MODE_CNTL>().multi_prim_ib_ena != 0;
  uint32_t reset_index = regs.Get<reg::VGT_MULTI_PRIM_IB_RESET_INDX>().reset_indx;
  uint32_t raw_min = UINT32_MAX, raw_max = 0, eff_min = UINT32_MAX,
           eff_max = 0, outside = 0, ffff = 0;
  auto consider = [&](uint32_t raw) {
    raw_min = std::min(raw_min, raw);
    raw_max = std::max(raw_max, raw);
    uint32_t eff = (raw + offset) & xenos::kVertexIndexMask;
    eff_min = std::min(eff_min, eff);
    eff_max = std::max(eff_max, eff);
    if (eff < vgt_min || eff > vgt_max) {
      ++outside;
    }
  };
  if (indexed) {
    uint32_t index_size = ib32 ? 4 : 2;
    uint32_t count = uint32_t(
        std::min(size_t(index_count), ib_length / index_size));
    if (!count || ib_base >= 0x20000000u ||
        ib_base + uint64_t(count) * index_size > 0x20000000u) {
      return;
    }
    const uint8_t* p = memory.TranslatePhysical(ib_base);
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t raw;
      if (ib32) {
        raw = xenos::GpuSwap(reinterpret_cast<const uint32_t*>(p)[i],
                             ib_endian);
        if (reset && (raw & 0xFFFFFF) == (reset_index & 0xFFFFFF)) {
          continue;
        }
      } else {
        raw = xenos::GpuSwap(reinterpret_cast<const uint16_t*>(p)[i],
                             ib_endian);
        if (reset && raw == (reset_index & 0xFFFF)) {
          continue;
        }
        if (!reset && raw == 0xFFFF) {
          ++ffff;
        }
      }
      consider(raw);
    }
  } else {
    consider(0);
    consider(index_count - 1);
  }
  if (eff_min > eff_max) {
    return;
  }
  bool any_oob = false, any_oob_clamped = false;
  uint64_t f16ext = 0;
  std::string detail;
  for (const Shader::VertexBinding& vb : vs.vertex_bindings()) {
    if (!vb.stride_words) {
      continue;
    }
    bool index_is_r0x = true;
    uint32_t need_words = 0;
    for (const auto& attribute : vb.attributes) {
      const ParsedVertexFetchInstruction& fi = attribute.fetch_instr;
      if (!fi.is_mini_fetch) {
        const InstructionOperand& op = fi.operands[0];
        if (op.storage_source != InstructionStorageSource::kRegister ||
            op.storage_index != 0 ||
            op.storage_addressing_mode !=
                InstructionStorageAddressingMode::kAbsolute ||
            op.GetComponent(0) != SwizzleSource::kX) {
          index_is_r0x = false;
        }
      }
      need_words = std::max(
          need_words, uint32_t(std::max(fi.attributes.offset, int32_t(0))) +
                          XdrVertexFormatWords(fi.attributes.data_format));
    }
    if (!index_is_r0x) {
      continue;
    }
    xenos::xe_gpu_vertex_fetch_t vf = regs.GetVertexFetch(vb.fetch_constant);
    uint32_t clamped_max = std::min(std::max(eff_max, vgt_min), vgt_max);
    uint64_t end = uint64_t(eff_max) * vb.stride_words + need_words;
    uint64_t end_clamped = uint64_t(clamped_max) * vb.stride_words + need_words;
    bool oob = end > vf.size;
    bool oob_clamped = end_clamped > vf.size;
    any_oob |= oob;
    any_oob_clamped |= oob_clamped;
    // float16 components with the exponent 31 within the fetched range.
    uint64_t binding_f16ext = 0;
    for (const auto& attribute : vb.attributes) {
      const ParsedVertexFetchInstruction& fi = attribute.fetch_instr;
      if (fi.attributes.data_format != xenos::VertexFormat::k_16_16_FLOAT &&
          fi.attributes.data_format !=
              xenos::VertexFormat::k_16_16_16_16_FLOAT) {
        continue;
      }
      uint32_t words = XdrVertexFormatWords(fi.attributes.data_format);
      uint32_t v_end = std::min(eff_max, eff_min + 65535u);
      for (uint32_t v = eff_min; v <= v_end; ++v) {
        uint64_t word_index =
            uint64_t(v) * vb.stride_words + std::max(fi.attributes.offset, 0);
        if (word_index + words > vf.size) {
          break;
        }
        uint64_t address = (uint64_t(vf.address) + word_index) << 2;
        if (address + words * 4 > 0x20000000u) {
          break;
        }
        const uint32_t* w = reinterpret_cast<const uint32_t*>(
            memory.TranslatePhysical(uint32_t(address)));
        for (uint32_t k = 0; k < words; ++k) {
          uint32_t d = xenos::GpuSwap(w[k], vf.endian);
          binding_f16ext += ((d >> 10) & 0x1F) == 0x1F;
          binding_f16ext += ((d >> 26) & 0x1F) == 0x1F;
        }
      }
    }
    f16ext += binding_f16ext;
    if (oob || binding_f16ext) {
      detail += fmt::format(
          " vf{} {:08X} {:08X} size {} stride {} need {} end {} end_cl {}{}",
          vb.fetch_constant, vf.dword_0, vf.dword_1, uint32_t(vf.size),
          vb.stride_words, need_words, end, end_clamped,
          binding_f16ext ? fmt::format(" f16ext {}", binding_f16ext) : "");
    }
  }
  st_outside += outside != 0;
  st_oob += any_oob;
  st_oob_clamped += any_oob_clamped;
  // Auto-indexed draws often derive the fetch index from r0.x in the shader
  // (instancing), so their "oob" is only a hint; indexed draws fetch with the
  // index itself.
  st_oob_indexed += any_oob && indexed;
  st_ffff += ffff != 0;
  st_f16ext_draws += f16ext != 0;
  st_f16ext_values += f16ext;
  if ((outside || (any_oob && indexed) || ffff || f16ext) && st_lines < cap) {
    ++st_lines;
    XELOGI(
        "XDR: vtxdiag frame {} idx {} vs {:016X} ps {:016X} n {} {} reset {} "
        "raw {}..{} off {:X} eff {}..{} vgt {}..{} outside {} ffff {}{}",
        frame, draw_index, vs.ucode_data_hash(), ps_hash, index_count,
        indexed ? (ib32 ? "i32" : "i16") : "auto", reset ? 1 : 0, raw_min,
        raw_max, offset, eff_min, eff_max, vgt_min, vgt_max, outside, ffff,
        detail);
  }
}

// XeniaDestiny: GFX-V vsdiag (2026-10-13). ctl key vsdiag=<vertex shader hash, hex> (XdrGpuState::vs_diag). For the draws of that
// vertex shader (the first 48 after each set): the vertex fetch constants with their attributes and the first words of the vertex
// data, the texture fetch constants of the vertex and pixel shaders, the float constants (the ones the shader reads, as ranges, and
// the named ones c84 c85 c88-c95 c254 c255), and for the vertex shader's float16 textures a CPU count of the texels with the
// exponent 31 (Xenos extended range; the host reads it as Inf / NaN) over the first 8 draws, at most 32 MB a texture.
// Off (vs_diag 0): one compare per draw in IssueDraw.
// Xenos float16: exponent 31 is an ordinary, larger value (no Inf / NaN).
float XdrVsDiagHalf(uint16_t h) {
  float sign = (h & 0x8000) ? -1.0f : 1.0f;
  int e = (h >> 10) & 31;
  uint32_t m = h & 1023;
  if (e == 0) {
    return sign * std::ldexp(float(m), -24);
  }
  return sign * std::ldexp(float(m + 1024), e - 25);
}

void XdrVsDiagTexture(const char* tag, uint32_t slot,
                      const xenos::xe_gpu_texture_fetch_t& f,
                      const Memory& memory, bool scan) {
  uint32_t format = uint32_t(f.format);
  uint32_t w = f.size_2d.width + 1, h = f.size_2d.height + 1;
  uint32_t base = uint32_t(f.base_address) << 12;
  XELOGI(
      "XDR: vsdiag {} slot {} dwords {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
      "format {} dim {} base {:08X} size {}x{} pitch {}px tiled {} numfmt {} "
      "sign {},{},{},{} clamp {},{},{} exp_adjust {} swizzle {:03X} mips {}..{} "
      "endian {} lod_bias {} stacked {}",
      tag, slot, f.dword_0, f.dword_1, f.dword_2, f.dword_3, f.dword_4,
      f.dword_5, format, uint32_t(f.dimension), base, w, h,
      uint32_t(f.pitch) * 32, uint32_t(f.tiled), uint32_t(f.num_format),
      uint32_t(f.sign_x), uint32_t(f.sign_y), uint32_t(f.sign_z),
      uint32_t(f.sign_w), uint32_t(f.clamp_x), uint32_t(f.clamp_y),
      uint32_t(f.clamp_z), int32_t(f.exp_adjust), uint32_t(f.swizzle),
      uint32_t(f.mip_min_level), uint32_t(f.mip_max_level),
      uint32_t(f.endianness), int32_t(f.lod_bias), uint32_t(f.stacked));
  // 30 k_16_FLOAT, 31 k_16_16_FLOAT, 32 k_16_16_16_16_FLOAT (TextureFormat).
  if (!scan || (format != 30 && format != 31 && format != 32) || base == 0 ||
      base >= 0x20000000u) {
    return;
  }
  uint32_t bpt = format == 30 ? 2 : (format == 31 ? 4 : 8);
  uint64_t pw = ((w + 31) / 32) * 32, ph = ((h + 31) / 32) * 32;
  uint64_t bytes = std::max(pw * ph * bpt, uint64_t(f.pitch) * 32 * bpt * ph);
  bytes = std::min<uint64_t>(bytes, uint64_t(32) << 20);
  const uint8_t* p = memory.TranslatePhysical<const uint8_t*>(base);
  uint64_t halves = 0, e31 = 0, e31_inf = 0, e31_nan = 0;
  float fin_max = 0.0f;
  for (uint64_t i = 0; i + 4 <= bytes; i += 4) {
    uint32_t raw;
    std::memcpy(&raw, p + i, 4);
    uint32_t d = xenos::GpuSwap(raw, f.endianness);
    for (uint32_t k = 0; k < 2; ++k) {
      uint16_t hv = uint16_t(d >> (16 * k));
      ++halves;
      if (((hv >> 10) & 31) == 31) {
        ++e31;
        if ((hv & 1023) == 0) {
          ++e31_inf;
        } else {
          ++e31_nan;
        }
      }
      fin_max = std::max(fin_max, std::fabs(XdrVsDiagHalf(hv)));
    }
  }
  XELOGI(
      "XDR: vsdiag {} slot {} f16 scan base {:08X} bytes {} halves {} exp31 {} "
      "(mantissa 0 {} nonzero {}) finite_max {:g}",
      tag, slot, base, bytes, halves, e31, e31_inf, e31_nan, fin_max);
}

void XdrVsDiag(const RegisterFile& regs, const Memory& memory,
               const Shader& vs, const Shader* ps, uint32_t draw, uint64_t frame,
               uint32_t index_count, xenos::PrimitiveType prim) {
  XdrGpuState& xg = XdrGpu();
  if (xg.vs_diag_draws >= 48) {
    return;
  }
  bool scan = xg.vs_diag_draws < 8;
  ++xg.vs_diag_draws;
  XELOGI(
      "XDR: vsdiag draw {} frame {} vs {:016X} ps {:016X} prim {} n {} scan {}",
      draw, frame, vs.ucode_data_hash(), ps ? ps->ucode_data_hash() : 0,
      uint32_t(prim), index_count, scan ? 1 : 0);
  for (const Shader::VertexBinding& vb : vs.vertex_bindings()) {
    xenos::xe_gpu_vertex_fetch_t vf = regs.GetVertexFetch(vb.fetch_constant);
    std::string attrs;
    for (const Shader::VertexBinding::Attribute& a : vb.attributes) {
      const ParsedVertexFetchInstruction::Attributes& at =
          a.fetch_instr.attributes;
      attrs += fmt::format(" [fmt {} off {} stride {} exp_adj {} rf {}]",
                           uint32_t(at.data_format), at.offset, at.stride,
                           at.exp_adjust, uint32_t(at.signed_rf_mode));
    }
    XELOGI(
        "XDR: vsdiag vfetch slot {} dwords {:08X} {:08X} type {} addr {:08X} "
        "size {} words endian {} stride {} words attrs{}",
        vb.fetch_constant, vf.dword_0, vf.dword_1, uint32_t(vf.type),
        uint32_t(vf.address) << 2, uint32_t(vf.size), uint32_t(vf.endian),
        vb.stride_words, attrs);
    if (vf.size && vf.address) {
      const uint8_t* p = memory.TranslatePhysical<const uint8_t*>(
          uint32_t(vf.address) << 2);
      std::string first;
      for (uint32_t i = 0; i < 8 && i < uint32_t(vf.size); ++i) {
        uint32_t raw;
        std::memcpy(&raw, p + 4 * i, 4);
        first += fmt::format(" {:08X}", xenos::GpuSwap(raw, vf.endian));
      }
      XELOGI("XDR: vsdiag vfetch slot {} first words{}", vb.fetch_constant,
             first);
    }
  }
  for (const Shader::TextureBinding& tb : vs.texture_bindings()) {
    XdrVsDiagTexture("vtex", tb.fetch_constant,
                     regs.GetTextureFetch(tb.fetch_constant), memory, scan);
  }
  if (ps) {
    for (const Shader::TextureBinding& tb : ps->texture_bindings()) {
      XdrVsDiagTexture("ptex", tb.fetch_constant,
                       regs.GetTextureFetch(tb.fetch_constant), memory, false);
    }
  }
  const Shader::ConstantRegisterMap& cm = vs.constant_register_map();
  auto used = [&cm](uint32_t c) {
    return c < 256 && ((cm.float_bitmap[c >> 6] >> (c & 63)) & 1) != 0;
  };
  std::string ranges;
  uint32_t n_used = 0;
  int run_lo = -1, run_hi = -1;
  for (int c = 0; c <= 256; ++c) {
    if (c < 256 && used(c)) {
      ++n_used;
      if (run_lo < 0) {
        run_lo = c;
      }
      run_hi = c;
    } else if (run_lo >= 0) {
      ranges += run_hi > run_lo ? fmt::format(" {}-{}", run_lo, run_hi)
                                : fmt::format(" {}", run_lo);
      run_lo = -1;
    }
  }
  XELOGI("XDR: vsdiag consts read {} dynamic {} ranges{}", n_used,
         cm.float_dynamic_addressing ? 1 : 0, ranges);
  for (uint32_t c : {84u, 85u, 88u, 89u, 90u, 91u, 92u, 93u, 94u, 95u, 254u,
                     255u}) {
    uint32_t r = XE_GPU_REG_SHADER_CONSTANT_000_X + c * 4;
    XELOGI(
        "XDR: vsdiag const c{} read {} value ({:g}, {:g}, {:g}, {:g}) raw "
        "{:08X} {:08X} {:08X} {:08X}",
        c, used(c) ? 1 : 0, xe::memory::Reinterpret<float>(regs[r]),
        xe::memory::Reinterpret<float>(regs[r + 1]),
        xe::memory::Reinterpret<float>(regs[r + 2]),
        xe::memory::Reinterpret<float>(regs[r + 3]), regs[r], regs[r + 1],
        regs[r + 2], regs[r + 3]);
  }
  // XeniaDestiny: vsdiag_c=<lo>-<hi> (PT2-D round 3): every float constant in the range.
  if (XdrGpu().vs_diag_c_on) {
    for (uint32_t c = XdrGpu().vs_diag_c_lo;
         c <= XdrGpu().vs_diag_c_hi && c < 256; ++c) {
      uint32_t r = XE_GPU_REG_SHADER_CONSTANT_000_X + c * 4;
      XELOGI(
          "XDR: vsdiag range c{} used {} value ({:g}, {:g}, {:g}, {:g}) raw "
          "{:08X} {:08X} {:08X} {:08X}",
          c, used(c) ? 1 : 0, xe::memory::Reinterpret<float>(regs[r]),
          xe::memory::Reinterpret<float>(regs[r + 1]),
          xe::memory::Reinterpret<float>(regs[r + 2]),
          xe::memory::Reinterpret<float>(regs[r + 3]), regs[r], regs[r + 1],
          regs[r + 2], regs[r + 3]);
    }
  }
}
}  // namespace

const VkDescriptorPoolSize
    VulkanCommandProcessor::kDescriptorPoolSizeUniformBuffer = {
        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        SpirvShaderTranslator::kConstantBufferCount*
            kLinkedTypeDescriptorPoolSetCount};

const VkDescriptorPoolSize
    VulkanCommandProcessor::kDescriptorPoolSizeStorageBuffer = {
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kLinkedTypeDescriptorPoolSetCount};

// 2x descriptors for texture images because of unsigned and signed bindings.
const VkDescriptorPoolSize
    VulkanCommandProcessor::kDescriptorPoolSizeTextures[2] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
         2 * kLinkedTypeDescriptorPoolSetCount},
        {VK_DESCRIPTOR_TYPE_SAMPLER, kLinkedTypeDescriptorPoolSetCount},
};

VulkanCommandProcessor::VulkanCommandProcessor(
    VulkanGraphicsSystem* graphics_system, kernel::KernelState* kernel_state)
    : CommandProcessor(graphics_system, kernel_state),
      completion_timeline_(static_cast<const ui::vulkan::VulkanProvider*>(
                               graphics_system->provider())
                               ->vulkan_device()),
      deferred_command_buffer_(*this),
      transient_descriptor_allocator_uniform_buffer_(
          static_cast<const ui::vulkan::VulkanProvider*>(
              graphics_system->provider())
              ->vulkan_device(),
          &kDescriptorPoolSizeUniformBuffer, 1,
          kLinkedTypeDescriptorPoolSetCount),
      transient_descriptor_allocator_storage_buffer_(
          static_cast<const ui::vulkan::VulkanProvider*>(
              graphics_system->provider())
              ->vulkan_device(),
          &kDescriptorPoolSizeStorageBuffer, 1,
          kLinkedTypeDescriptorPoolSetCount),
      transient_descriptor_allocator_textures_(
          static_cast<const ui::vulkan::VulkanProvider*>(
              graphics_system->provider())
              ->vulkan_device(),
          kDescriptorPoolSizeTextures,
          uint32_t(xe::countof(kDescriptorPoolSizeTextures)),
          kLinkedTypeDescriptorPoolSetCount) {}

VulkanCommandProcessor::~VulkanCommandProcessor() = default;

void VulkanCommandProcessor::ClearCaches() {
  CommandProcessor::ClearCaches();
  cache_clear_requested_ = true;
}

void VulkanCommandProcessor::InitializeShaderStorage(
    const std::filesystem::path& cache_root, uint32_t title_id, bool blocking) {
  CommandProcessor::InitializeShaderStorage(cache_root, title_id, blocking);
  pipeline_cache_->InitializeShaderStorage(cache_root, title_id, blocking);
}

void VulkanCommandProcessor::TracePlaybackWroteMemory(uint32_t base_ptr,
                                                      uint32_t length) {
  shared_memory_->MemoryInvalidationCallback(base_ptr, length, true);
  primitive_processor_->MemoryInvalidationCallback(base_ptr, length, true);
}

void VulkanCommandProcessor::RestoreEdramSnapshot(const void* snapshot) {}

std::string VulkanCommandProcessor::GetWindowTitleText() const {
  std::ostringstream title;
  title << "Vulkan";
  if (render_target_cache_) {
    switch (render_target_cache_->GetPath()) {
      case RenderTargetCache::Path::kHostRenderTargets:
        title << " - FBO";
        break;
      case RenderTargetCache::Path::kPixelShaderInterlock:
        title << " - FSI";
        break;
      default:
        break;
    }
    uint32_t draw_resolution_scale_x =
        texture_cache_ ? texture_cache_->draw_resolution_scale_x() : 1;
    uint32_t draw_resolution_scale_y =
        texture_cache_ ? texture_cache_->draw_resolution_scale_y() : 1;
    if (draw_resolution_scale_x > 1 || draw_resolution_scale_y > 1) {
      title << ' ' << draw_resolution_scale_x << 'x' << draw_resolution_scale_y;
    }
  }
  title << " - HEAVILY INCOMPLETE, early development";
  return title.str();
}

bool VulkanCommandProcessor::SetupContext() {
  if (!CommandProcessor::SetupContext()) {
    XELOGE("Failed to initialize base command processor context");
    return false;
  }

  // XeniaDestiny (SC-B): the shader-creation hook (--xdr_shader_hook), before the title runs.
  xdr_shader_hook::Install();

  // XeniaDestiny (DP-2): --xdr_replay_stats=<frames> logs the replay cost.
  xdr_replay_stats_every_ = cvars::xdr_replay_stats;
  xdr_replay_stats_ = {};
  XELOGI("XDR: replay thread {} (xdr_replay_thread)",
         cvars::xdr_replay_thread ? "on" : "off");

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      vulkan_device->properties();

  // The unconditional inclusion of the vertex shader stage also covers the case
  // of manual index / factor buffer fetch (the system constants and the shared
  // memory are needed for that) in the tessellation vertex shader when
  // fullDrawIndexUint32 is not supported.
  guest_shader_pipeline_stages_ = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
  guest_shader_vertex_stages_ = VK_SHADER_STAGE_VERTEX_BIT;
  if (device_properties.tessellationShader) {
    guest_shader_pipeline_stages_ |=
        VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
    guest_shader_vertex_stages_ |= VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
  }
  if (!device_properties.vertexPipelineStoresAndAtomics) {
    // For memory export from vertex shaders converted to compute shaders.
    guest_shader_pipeline_stages_ |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    guest_shader_vertex_stages_ |= VK_SHADER_STAGE_COMPUTE_BIT;
  }

  // 16384 is bigger than any single uniform buffer that Xenia needs, but is the
  // minimum maxUniformBufferRange, thus the safe minimum amount.
  uniform_buffer_pool_ = std::make_unique<ui::vulkan::VulkanUploadBufferPool>(
      vulkan_device, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
      xe::align(std::max(ui::GraphicsUploadBufferPool::kDefaultPageSize,
                         size_t(16384)),
                size_t(device_properties.minUniformBufferOffsetAlignment)));

  // Descriptor set layouts that don't depend on the setup of other subsystems.
  VkShaderStageFlags guest_shader_stages =
      guest_shader_vertex_stages_ | VK_SHADER_STAGE_FRAGMENT_BIT;
  // Empty.
  VkDescriptorSetLayoutCreateInfo descriptor_set_layout_create_info;
  descriptor_set_layout_create_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  descriptor_set_layout_create_info.pNext = nullptr;
  descriptor_set_layout_create_info.flags = 0;
  descriptor_set_layout_create_info.bindingCount = 0;
  descriptor_set_layout_create_info.pBindings = nullptr;
  if (dfn.vkCreateDescriptorSetLayout(
          device, &descriptor_set_layout_create_info, nullptr,
          &descriptor_set_layout_empty_) != VK_SUCCESS) {
    XELOGE("Failed to create an empty Vulkan descriptor set layout");
    return false;
  }
  // Guest draw constants.
  VkDescriptorSetLayoutBinding descriptor_set_layout_bindings_constants
      [SpirvShaderTranslator::kConstantBufferCount] = {};
  for (uint32_t i = 0; i < SpirvShaderTranslator::kConstantBufferCount; ++i) {
    VkDescriptorSetLayoutBinding& constants_binding =
        descriptor_set_layout_bindings_constants[i];
    constants_binding.binding = i;
    constants_binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    constants_binding.descriptorCount = 1;
    constants_binding.pImmutableSamplers = nullptr;
  }
  descriptor_set_layout_bindings_constants
      [SpirvShaderTranslator::kConstantBufferSystem]
          .stageFlags =
      guest_shader_stages |
      (device_properties.tessellationShader
           ? VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT
           : 0) |
      (device_properties.geometryShader ? VK_SHADER_STAGE_GEOMETRY_BIT : 0);
  descriptor_set_layout_bindings_constants
      [SpirvShaderTranslator::kConstantBufferFloatVertex]
          .stageFlags = guest_shader_vertex_stages_;
  descriptor_set_layout_bindings_constants
      [SpirvShaderTranslator::kConstantBufferFloatPixel]
          .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  descriptor_set_layout_bindings_constants
      [SpirvShaderTranslator::kConstantBufferBoolLoop]
          .stageFlags = guest_shader_stages;
  descriptor_set_layout_bindings_constants
      [SpirvShaderTranslator::kConstantBufferFetch]
          .stageFlags = guest_shader_stages;
  descriptor_set_layout_create_info.bindingCount =
      uint32_t(xe::countof(descriptor_set_layout_bindings_constants));
  descriptor_set_layout_create_info.pBindings =
      descriptor_set_layout_bindings_constants;
  if (dfn.vkCreateDescriptorSetLayout(
          device, &descriptor_set_layout_create_info, nullptr,
          &descriptor_set_layout_constants_) != VK_SUCCESS) {
    XELOGE(
        "Failed to create a Vulkan descriptor set layout for guest draw "
        "constant buffers");
    return false;
  }
  // Transient: storage buffer for compute shaders.
  VkDescriptorSetLayoutBinding descriptor_set_layout_binding_transient;
  descriptor_set_layout_binding_transient.binding = 0;
  descriptor_set_layout_binding_transient.descriptorType =
      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  descriptor_set_layout_binding_transient.descriptorCount = 1;
  descriptor_set_layout_binding_transient.stageFlags =
      VK_SHADER_STAGE_COMPUTE_BIT;
  descriptor_set_layout_binding_transient.pImmutableSamplers = nullptr;
  descriptor_set_layout_create_info.bindingCount = 1;
  descriptor_set_layout_create_info.pBindings =
      &descriptor_set_layout_binding_transient;
  if (dfn.vkCreateDescriptorSetLayout(
          device, &descriptor_set_layout_create_info, nullptr,
          &descriptor_set_layouts_single_transient_[size_t(
              SingleTransientDescriptorLayout::kStorageBufferCompute)]) !=
      VK_SUCCESS) {
    XELOGE(
        "Failed to create a Vulkan descriptor set layout for a storage buffer "
        "bound to the compute shader");
    return false;
  }

  shared_memory_ = std::make_unique<VulkanSharedMemory>(
      *this, *memory_, trace_writer_, guest_shader_pipeline_stages_);
  if (!shared_memory_->Initialize()) {
    XELOGE("Failed to initialize shared memory");
    return false;
  }

  primitive_processor_ = std::make_unique<VulkanPrimitiveProcessor>(
      *register_file_, *memory_, trace_writer_, *shared_memory_, *this);
  if (!primitive_processor_->Initialize()) {
    XELOGE("Failed to initialize the geometric primitive processor");
    return false;
  }

  uint32_t shared_memory_binding_count_log2 =
      SpirvShaderTranslator::GetSharedMemoryStorageBufferCountLog2(
          device_properties.maxStorageBufferRange);
  uint32_t shared_memory_binding_count = UINT32_C(1)
                                         << shared_memory_binding_count_log2;

  // Requires the transient descriptor set layouts.
  // Get draw resolution scale and clamp based on device capabilities
  uint32_t draw_resolution_scale_x, draw_resolution_scale_y;
  bool draw_resolution_scale_not_clamped =
      TextureCache::GetConfigDrawResolutionScale(draw_resolution_scale_x,
                                                 draw_resolution_scale_y);
  // XeniaDestiny: the requested scale, for the one-time log line below.
  uint32_t xdr_requested_scale_x = draw_resolution_scale_x;
  uint32_t xdr_requested_scale_y = draw_resolution_scale_y;
  // Check if sparse binding is supported for resolution scaling
  bool has_sparse_binding = device_properties.sparseBinding &&
                            device_properties.sparseResidencyBuffer;
  if (!TextureCache::ClampDrawResolutionScaleToMaxSupported(
          draw_resolution_scale_x, draw_resolution_scale_y, has_sparse_binding,
          0)) {
    draw_resolution_scale_not_clamped = false;
  }
  if (!draw_resolution_scale_not_clamped) {
    XELOGW(
        "The requested draw resolution scale is not supported by the device or "
        "the emulator, reducing to {}x{}",
        draw_resolution_scale_x, draw_resolution_scale_y);
  }
  // XeniaDestiny (SP2): reduce the scale to what the video memory holds.
  uint64_t xdr_vram_mb = 0;
  uint64_t xdr_vram_need_mb = 0;
  bool xdr_vram_clamped = false;
  {
    VkPhysicalDeviceMemoryProperties memory_properties;
    vulkan_device->vulkan_instance()
        ->functions()
        .vkGetPhysicalDeviceMemoryProperties(vulkan_device->physical_device(),
                                             &memory_properties);
    for (uint32_t i = 0; i < memory_properties.memoryHeapCount; ++i) {
      if (memory_properties.memoryHeaps[i].flags &
          VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
        xdr_vram_mb =
            std::max(xdr_vram_mb, memory_properties.memoryHeaps[i].size >> 20);
      }
    }
    auto need_mb = [](uint32_t x, uint32_t y) {
      return uint64_t(cvars::xdr_draw_scale_vram_base_mb) +
             uint64_t(cvars::xdr_draw_scale_vram_per_area_mb) * (x * y - 1);
    };
    xdr_vram_need_mb =
        need_mb(draw_resolution_scale_x, draw_resolution_scale_y);
    if (cvars::xdr_draw_scale_vram_clamp && xdr_vram_mb) {
      while (draw_resolution_scale_x * draw_resolution_scale_y > 1 &&
             need_mb(draw_resolution_scale_x, draw_resolution_scale_y) >
                 xdr_vram_mb) {
        // A square scale stays square (3x3 -> 2x2, never 2x3); otherwise the
        // larger axis first.
        if (draw_resolution_scale_x == draw_resolution_scale_y) {
          --draw_resolution_scale_x;
          --draw_resolution_scale_y;
        } else if (draw_resolution_scale_x > draw_resolution_scale_y) {
          --draw_resolution_scale_x;
        } else {
          --draw_resolution_scale_y;
        }
        xdr_vram_clamped = true;
      }
    }
  }
  if (xdr_vram_clamped) {
    XELOGW(
        "XDR: draw resolution scale {}x{} needs about {} MB of video memory, "
        "the GPU has {} MB: reducing to {}x{} (xdr_draw_scale_vram_clamp)",
        xdr_requested_scale_x, xdr_requested_scale_y, xdr_vram_need_mb,
        xdr_vram_mb, draw_resolution_scale_x, draw_resolution_scale_y);
  }
  // XeniaDestiny: one line per run proving the scale used (render presets).
  XELOGI("XDR: draw resolution scale {}x{} (requested {}x{}){}",
         draw_resolution_scale_x, draw_resolution_scale_y,
         xdr_requested_scale_x, xdr_requested_scale_y,
         xdr_vram_mb
             ? fmt::format(", video memory {} MB, {}x{} needs about {} MB",
                           xdr_vram_mb, xdr_requested_scale_x,
                           xdr_requested_scale_y, xdr_vram_need_mb)
             : std::string());

  render_target_cache_ = std::make_unique<VulkanRenderTargetCache>(
      *register_file_, *memory_, trace_writer_, draw_resolution_scale_x,
      draw_resolution_scale_y, *this);
  if (!render_target_cache_->Initialize(shared_memory_binding_count)) {
    XELOGE("Failed to initialize the render target cache");
    return false;
  }

  // Shared memory and EDRAM descriptor set layout.
  bool edram_fragment_shader_interlock =
      render_target_cache_->GetPath() ==
      RenderTargetCache::Path::kPixelShaderInterlock;
  VkDescriptorSetLayoutBinding
      shared_memory_and_edram_descriptor_set_layout_bindings[2];
  shared_memory_and_edram_descriptor_set_layout_bindings[0].binding = 0;
  shared_memory_and_edram_descriptor_set_layout_bindings[0].descriptorType =
      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  shared_memory_and_edram_descriptor_set_layout_bindings[0].descriptorCount =
      shared_memory_binding_count;
  shared_memory_and_edram_descriptor_set_layout_bindings[0].stageFlags =
      guest_shader_stages;
  shared_memory_and_edram_descriptor_set_layout_bindings[0].pImmutableSamplers =
      nullptr;
  VkDescriptorSetLayoutCreateInfo
      shared_memory_and_edram_descriptor_set_layout_create_info;
  shared_memory_and_edram_descriptor_set_layout_create_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  shared_memory_and_edram_descriptor_set_layout_create_info.pNext = nullptr;
  shared_memory_and_edram_descriptor_set_layout_create_info.flags = 0;
  shared_memory_and_edram_descriptor_set_layout_create_info.pBindings =
      shared_memory_and_edram_descriptor_set_layout_bindings;
  if (edram_fragment_shader_interlock) {
    // EDRAM.
    shared_memory_and_edram_descriptor_set_layout_bindings[1].binding = 1;
    shared_memory_and_edram_descriptor_set_layout_bindings[1].descriptorType =
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    shared_memory_and_edram_descriptor_set_layout_bindings[1].descriptorCount =
        1;
    shared_memory_and_edram_descriptor_set_layout_bindings[1].stageFlags =
        VK_SHADER_STAGE_FRAGMENT_BIT;
    shared_memory_and_edram_descriptor_set_layout_bindings[1]
        .pImmutableSamplers = nullptr;
    shared_memory_and_edram_descriptor_set_layout_create_info.bindingCount = 2;
  } else {
    shared_memory_and_edram_descriptor_set_layout_create_info.bindingCount = 1;
  }
  if (dfn.vkCreateDescriptorSetLayout(
          device, &shared_memory_and_edram_descriptor_set_layout_create_info,
          nullptr,
          &descriptor_set_layout_shared_memory_and_edram_) != VK_SUCCESS) {
    XELOGE(
        "Failed to create a Vulkan descriptor set layout for the shared memory "
        "and the EDRAM");
    return false;
  }

  pipeline_cache_ = std::make_unique<VulkanPipelineCache>(
      *this, *register_file_, *render_target_cache_,
      guest_shader_vertex_stages_);
  if (!pipeline_cache_->Initialize()) {
    XELOGE("Failed to initialize the graphics pipeline cache");
    return false;
  }

  // Requires the transient descriptor set layouts.
  // Use the same draw resolution scale as render target cache
  texture_cache_ = VulkanTextureCache::Create(
      *register_file_, *shared_memory_, draw_resolution_scale_x,
      draw_resolution_scale_y, *this, guest_shader_pipeline_stages_);
  if (!texture_cache_) {
    XELOGE("Failed to initialize the texture cache");
    return false;
  }

  // Shared memory and EDRAM common bindings.
  VkDescriptorPoolSize descriptor_pool_sizes[1];
  descriptor_pool_sizes[0].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  descriptor_pool_sizes[0].descriptorCount =
      shared_memory_binding_count + uint32_t(edram_fragment_shader_interlock);
  VkDescriptorPoolCreateInfo descriptor_pool_create_info;
  descriptor_pool_create_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  descriptor_pool_create_info.pNext = nullptr;
  descriptor_pool_create_info.flags = 0;
  descriptor_pool_create_info.maxSets = 1;
  descriptor_pool_create_info.poolSizeCount = 1;
  descriptor_pool_create_info.pPoolSizes = descriptor_pool_sizes;
  if (dfn.vkCreateDescriptorPool(device, &descriptor_pool_create_info, nullptr,
                                 &shared_memory_and_edram_descriptor_pool_) !=
      VK_SUCCESS) {
    XELOGE(
        "Failed to create the Vulkan descriptor pool for shared memory and "
        "EDRAM");
    return false;
  }
  VkDescriptorSetAllocateInfo descriptor_set_allocate_info;
  descriptor_set_allocate_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  descriptor_set_allocate_info.pNext = nullptr;
  descriptor_set_allocate_info.descriptorPool =
      shared_memory_and_edram_descriptor_pool_;
  descriptor_set_allocate_info.descriptorSetCount = 1;
  descriptor_set_allocate_info.pSetLayouts =
      &descriptor_set_layout_shared_memory_and_edram_;
  if (dfn.vkAllocateDescriptorSets(device, &descriptor_set_allocate_info,
                                   &shared_memory_and_edram_descriptor_set_) !=
      VK_SUCCESS) {
    XELOGE(
        "Failed to allocate the Vulkan descriptor set for shared memory and "
        "EDRAM");
    return false;
  }
  VkDescriptorBufferInfo
      shared_memory_descriptor_buffers_info[SharedMemory::kBufferSize /
                                            (128 << 20)];
  uint32_t shared_memory_binding_range =
      SharedMemory::kBufferSize >> shared_memory_binding_count_log2;
  for (uint32_t i = 0; i < shared_memory_binding_count; ++i) {
    VkDescriptorBufferInfo& shared_memory_descriptor_buffer_info =
        shared_memory_descriptor_buffers_info[i];
    shared_memory_descriptor_buffer_info.buffer = shared_memory_->buffer();
    shared_memory_descriptor_buffer_info.offset =
        shared_memory_binding_range * i;
    shared_memory_descriptor_buffer_info.range = shared_memory_binding_range;
  }
  VkWriteDescriptorSet write_descriptor_sets[2];
  VkWriteDescriptorSet& write_descriptor_set_shared_memory =
      write_descriptor_sets[0];
  write_descriptor_set_shared_memory.sType =
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  write_descriptor_set_shared_memory.pNext = nullptr;
  write_descriptor_set_shared_memory.dstSet =
      shared_memory_and_edram_descriptor_set_;
  write_descriptor_set_shared_memory.dstBinding = 0;
  write_descriptor_set_shared_memory.dstArrayElement = 0;
  write_descriptor_set_shared_memory.descriptorCount =
      shared_memory_binding_count;
  write_descriptor_set_shared_memory.descriptorType =
      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  write_descriptor_set_shared_memory.pImageInfo = nullptr;
  write_descriptor_set_shared_memory.pBufferInfo =
      shared_memory_descriptor_buffers_info;
  write_descriptor_set_shared_memory.pTexelBufferView = nullptr;
  VkDescriptorBufferInfo edram_descriptor_buffer_info;
  if (edram_fragment_shader_interlock) {
    edram_descriptor_buffer_info.buffer = render_target_cache_->edram_buffer();
    edram_descriptor_buffer_info.offset = 0;
    edram_descriptor_buffer_info.range = VK_WHOLE_SIZE;
    VkWriteDescriptorSet& write_descriptor_set_edram = write_descriptor_sets[1];
    write_descriptor_set_edram.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write_descriptor_set_edram.pNext = nullptr;
    write_descriptor_set_edram.dstSet = shared_memory_and_edram_descriptor_set_;
    write_descriptor_set_edram.dstBinding = 1;
    write_descriptor_set_edram.dstArrayElement = 0;
    write_descriptor_set_edram.descriptorCount = 1;
    write_descriptor_set_edram.descriptorType =
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write_descriptor_set_edram.pImageInfo = nullptr;
    write_descriptor_set_edram.pBufferInfo = &edram_descriptor_buffer_info;
    write_descriptor_set_edram.pTexelBufferView = nullptr;
  }
  dfn.vkUpdateDescriptorSets(device,
                             1 + uint32_t(edram_fragment_shader_interlock),
                             write_descriptor_sets, 0, nullptr);

  // Swap objects.

  // Gamma ramp, either device-local and host-visible at once, or separate
  // device-local texel buffer and host-visible upload buffer.
  gamma_ramp_256_entry_table_current_frame_ = UINT32_MAX;
  gamma_ramp_pwl_current_frame_ = UINT32_MAX;
  // Try to create a device-local host-visible buffer first, to skip copying.
  constexpr uint32_t kGammaRampSize256EntryTable = sizeof(uint32_t) * 256;
  constexpr uint32_t kGammaRampSizePWL = sizeof(uint16_t) * 2 * 3 * 128;
  constexpr uint32_t kGammaRampSize =
      kGammaRampSize256EntryTable + kGammaRampSizePWL;
  VkBufferCreateInfo gamma_ramp_host_visible_buffer_create_info;
  gamma_ramp_host_visible_buffer_create_info.sType =
      VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  gamma_ramp_host_visible_buffer_create_info.pNext = nullptr;
  gamma_ramp_host_visible_buffer_create_info.flags = 0;
  gamma_ramp_host_visible_buffer_create_info.size =
      kGammaRampSize * kMaxFramesInFlight;
  gamma_ramp_host_visible_buffer_create_info.usage =
      VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
  gamma_ramp_host_visible_buffer_create_info.sharingMode =
      VK_SHARING_MODE_EXCLUSIVE;
  gamma_ramp_host_visible_buffer_create_info.queueFamilyIndexCount = 0;
  gamma_ramp_host_visible_buffer_create_info.pQueueFamilyIndices = nullptr;
  if (dfn.vkCreateBuffer(device, &gamma_ramp_host_visible_buffer_create_info,
                         nullptr, &gamma_ramp_buffer_) == VK_SUCCESS) {
    bool use_gamma_ramp_host_visible_buffer = false;
    VkMemoryRequirements gamma_ramp_host_visible_buffer_memory_requirements;
    dfn.vkGetBufferMemoryRequirements(
        device, gamma_ramp_buffer_,
        &gamma_ramp_host_visible_buffer_memory_requirements);
    uint32_t gamma_ramp_host_visible_buffer_memory_types =
        gamma_ramp_host_visible_buffer_memory_requirements.memoryTypeBits &
        (vulkan_device->memory_types().device_local &
         vulkan_device->memory_types().host_visible);
    VkMemoryAllocateInfo gamma_ramp_host_visible_buffer_memory_allocate_info;
    // Prefer a host-uncached (because it's write-only) memory type, but try a
    // host-cached host-visible device-local one as well.
    if (xe::bit_scan_forward(
            gamma_ramp_host_visible_buffer_memory_types &
                ~vulkan_device->memory_types().host_cached,
            &(gamma_ramp_host_visible_buffer_memory_allocate_info
                  .memoryTypeIndex)) ||
        xe::bit_scan_forward(
            gamma_ramp_host_visible_buffer_memory_types,
            &(gamma_ramp_host_visible_buffer_memory_allocate_info
                  .memoryTypeIndex))) {
      VkMemoryAllocateInfo*
          gamma_ramp_host_visible_buffer_memory_allocate_info_last =
              &gamma_ramp_host_visible_buffer_memory_allocate_info;
      gamma_ramp_host_visible_buffer_memory_allocate_info.sType =
          VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      gamma_ramp_host_visible_buffer_memory_allocate_info.pNext = nullptr;
      gamma_ramp_host_visible_buffer_memory_allocate_info.allocationSize =
          gamma_ramp_host_visible_buffer_memory_requirements.size;
      VkMemoryDedicatedAllocateInfo
          gamma_ramp_host_visible_buffer_memory_dedicated_allocate_info;
      if (vulkan_device->extensions().ext_1_1_KHR_dedicated_allocation) {
        gamma_ramp_host_visible_buffer_memory_allocate_info_last->pNext =
            &gamma_ramp_host_visible_buffer_memory_dedicated_allocate_info;
        gamma_ramp_host_visible_buffer_memory_allocate_info_last =
            reinterpret_cast<VkMemoryAllocateInfo*>(
                &gamma_ramp_host_visible_buffer_memory_dedicated_allocate_info);
        gamma_ramp_host_visible_buffer_memory_dedicated_allocate_info.sType =
            VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        gamma_ramp_host_visible_buffer_memory_dedicated_allocate_info.pNext =
            nullptr;
        gamma_ramp_host_visible_buffer_memory_dedicated_allocate_info.image =
            VK_NULL_HANDLE;
        gamma_ramp_host_visible_buffer_memory_dedicated_allocate_info.buffer =
            gamma_ramp_buffer_;
      }
      if (dfn.vkAllocateMemory(
              device, &gamma_ramp_host_visible_buffer_memory_allocate_info,
              nullptr, &gamma_ramp_buffer_memory_) == VK_SUCCESS) {
        if (dfn.vkBindBufferMemory(device, gamma_ramp_buffer_,
                                   gamma_ramp_buffer_memory_,
                                   0) == VK_SUCCESS) {
          if (dfn.vkMapMemory(device, gamma_ramp_buffer_memory_, 0,
                              VK_WHOLE_SIZE, 0,
                              &gamma_ramp_upload_mapping_) == VK_SUCCESS) {
            use_gamma_ramp_host_visible_buffer = true;
            gamma_ramp_upload_memory_size_ =
                gamma_ramp_host_visible_buffer_memory_allocate_info
                    .allocationSize;
            gamma_ramp_upload_memory_type_ =
                gamma_ramp_host_visible_buffer_memory_allocate_info
                    .memoryTypeIndex;
          }
        }
        if (!use_gamma_ramp_host_visible_buffer) {
          dfn.vkFreeMemory(device, gamma_ramp_buffer_memory_, nullptr);
          gamma_ramp_buffer_memory_ = VK_NULL_HANDLE;
        }
      }
    }
    if (!use_gamma_ramp_host_visible_buffer) {
      dfn.vkDestroyBuffer(device, gamma_ramp_buffer_, nullptr);
      gamma_ramp_buffer_ = VK_NULL_HANDLE;
    }
  }
  if (gamma_ramp_buffer_ == VK_NULL_HANDLE) {
    // Create separate buffers for the shader and uploading.
    if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
            vulkan_device, kGammaRampSize,
            VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT,
            ui::vulkan::util::MemoryPurpose::kDeviceLocal, gamma_ramp_buffer_,
            gamma_ramp_buffer_memory_)) {
      XELOGE("Failed to create the gamma ramp buffer");
      return false;
    }
    if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
            vulkan_device, kGammaRampSize * kMaxFramesInFlight,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            ui::vulkan::util::MemoryPurpose::kUpload, gamma_ramp_upload_buffer_,
            gamma_ramp_upload_buffer_memory_, &gamma_ramp_upload_memory_type_,
            &gamma_ramp_upload_memory_size_)) {
      XELOGE("Failed to create the gamma ramp upload buffer");
      return false;
    }
    if (dfn.vkMapMemory(device, gamma_ramp_upload_buffer_memory_, 0,
                        VK_WHOLE_SIZE, 0,
                        &gamma_ramp_upload_mapping_) != VK_SUCCESS) {
      XELOGE("Failed to map the gamma ramp upload buffer");
      return false;
    }
  }

  // Gamma ramp buffer views.
  uint32_t gamma_ramp_frame_count =
      gamma_ramp_upload_buffer_ == VK_NULL_HANDLE ? kMaxFramesInFlight : 1;
  VkBufferViewCreateInfo gamma_ramp_buffer_view_create_info;
  gamma_ramp_buffer_view_create_info.sType =
      VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
  gamma_ramp_buffer_view_create_info.pNext = nullptr;
  gamma_ramp_buffer_view_create_info.flags = 0;
  gamma_ramp_buffer_view_create_info.buffer = gamma_ramp_buffer_;
  // 256-entry table.
  gamma_ramp_buffer_view_create_info.format =
      VK_FORMAT_A2B10G10R10_UNORM_PACK32;
  gamma_ramp_buffer_view_create_info.range = kGammaRampSize256EntryTable;
  for (uint32_t i = 0; i < gamma_ramp_frame_count; ++i) {
    gamma_ramp_buffer_view_create_info.offset = kGammaRampSize * i;
    if (dfn.vkCreateBufferView(device, &gamma_ramp_buffer_view_create_info,
                               nullptr, &gamma_ramp_buffer_views_[i * 2]) !=
        VK_SUCCESS) {
      XELOGE("Failed to create a 256-entry table gamma ramp buffer view");
      return false;
    }
  }
  // Piecewise linear.
  gamma_ramp_buffer_view_create_info.format = VK_FORMAT_R16G16_UINT;
  gamma_ramp_buffer_view_create_info.range = kGammaRampSizePWL;
  for (uint32_t i = 0; i < gamma_ramp_frame_count; ++i) {
    gamma_ramp_buffer_view_create_info.offset =
        kGammaRampSize * i + kGammaRampSize256EntryTable;
    if (dfn.vkCreateBufferView(device, &gamma_ramp_buffer_view_create_info,
                               nullptr, &gamma_ramp_buffer_views_[i * 2 + 1]) !=
        VK_SUCCESS) {
      XELOGE("Failed to create a PWL gamma ramp buffer view");
      return false;
    }
  }

  // Swap descriptor set layouts.
  VkDescriptorSetLayoutBinding swap_descriptor_set_layout_binding;
  swap_descriptor_set_layout_binding.binding = 0;
  swap_descriptor_set_layout_binding.descriptorCount = 1;
  swap_descriptor_set_layout_binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  swap_descriptor_set_layout_binding.pImmutableSamplers = nullptr;
  VkDescriptorSetLayoutCreateInfo swap_descriptor_set_layout_create_info;
  swap_descriptor_set_layout_create_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  swap_descriptor_set_layout_create_info.pNext = nullptr;
  swap_descriptor_set_layout_create_info.flags = 0;
  swap_descriptor_set_layout_create_info.bindingCount = 1;
  swap_descriptor_set_layout_create_info.pBindings =
      &swap_descriptor_set_layout_binding;
  swap_descriptor_set_layout_binding.descriptorType =
      VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  if (dfn.vkCreateDescriptorSetLayout(
          device, &swap_descriptor_set_layout_create_info, nullptr,
          &swap_descriptor_set_layout_sampled_image_) != VK_SUCCESS) {
    XELOGE(
        "Failed to create the presentation sampled image descriptor set "
        "layout");
    return false;
  }
  swap_descriptor_set_layout_binding.descriptorType =
      VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  if (dfn.vkCreateDescriptorSetLayout(
          device, &swap_descriptor_set_layout_create_info, nullptr,
          &swap_descriptor_set_layout_uniform_texel_buffer_) != VK_SUCCESS) {
    XELOGE(
        "Failed to create the presentation uniform texel buffer descriptor set "
        "layout");
    return false;
  }

  // Swap descriptor pool.
  std::array<VkDescriptorPoolSize, 2> swap_descriptor_pool_sizes;
  VkDescriptorPoolCreateInfo swap_descriptor_pool_create_info;
  swap_descriptor_pool_create_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  swap_descriptor_pool_create_info.pNext = nullptr;
  swap_descriptor_pool_create_info.flags = 0;
  swap_descriptor_pool_create_info.maxSets = 0;
  swap_descriptor_pool_create_info.poolSizeCount = 0;
  swap_descriptor_pool_create_info.pPoolSizes =
      swap_descriptor_pool_sizes.data();
  // TODO(Triang3l): FXAA combined image and sampler sources.
  {
    VkDescriptorPoolSize& swap_descriptor_pool_size_sampled_image =
        swap_descriptor_pool_sizes[swap_descriptor_pool_create_info
                                       .poolSizeCount++];
    swap_descriptor_pool_size_sampled_image.type =
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    // Source images.
    swap_descriptor_pool_size_sampled_image.descriptorCount =
        kMaxFramesInFlight;
    swap_descriptor_pool_create_info.maxSets += kMaxFramesInFlight;
  }
  // 256-entry table and PWL gamma ramps. If the gamma ramp buffer is
  // host-visible, for multiple frames.
  uint32_t gamma_ramp_buffer_view_count = 2 * gamma_ramp_frame_count;
  {
    VkDescriptorPoolSize& swap_descriptor_pool_size_uniform_texel_buffer =
        swap_descriptor_pool_sizes[swap_descriptor_pool_create_info
                                       .poolSizeCount++];
    swap_descriptor_pool_size_uniform_texel_buffer.type =
        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
    swap_descriptor_pool_size_uniform_texel_buffer.descriptorCount =
        gamma_ramp_buffer_view_count;
    swap_descriptor_pool_create_info.maxSets += gamma_ramp_buffer_view_count;
  }
  if (dfn.vkCreateDescriptorPool(device, &swap_descriptor_pool_create_info,
                                 nullptr,
                                 &swap_descriptor_pool_) != VK_SUCCESS) {
    XELOGE("Failed to create the presentation descriptor pool");
    return false;
  }

  // Swap descriptor set allocation.
  VkDescriptorSetAllocateInfo swap_descriptor_set_allocate_info;
  swap_descriptor_set_allocate_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  swap_descriptor_set_allocate_info.pNext = nullptr;
  swap_descriptor_set_allocate_info.descriptorPool = swap_descriptor_pool_;
  swap_descriptor_set_allocate_info.descriptorSetCount = 1;
  swap_descriptor_set_allocate_info.pSetLayouts =
      &swap_descriptor_set_layout_uniform_texel_buffer_;
  for (uint32_t i = 0; i < gamma_ramp_buffer_view_count; ++i) {
    if (dfn.vkAllocateDescriptorSets(device, &swap_descriptor_set_allocate_info,
                                     &swap_descriptors_gamma_ramp_[i]) !=
        VK_SUCCESS) {
      XELOGE("Failed to allocate the gamma ramp descriptor sets");
      return false;
    }
  }
  swap_descriptor_set_allocate_info.pSetLayouts =
      &swap_descriptor_set_layout_sampled_image_;
  for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
    if (dfn.vkAllocateDescriptorSets(device, &swap_descriptor_set_allocate_info,
                                     &swap_descriptors_source_[i]) !=
        VK_SUCCESS) {
      XELOGE(
          "Failed to allocate the presentation source image descriptor sets");
      return false;
    }
  }

  // Gamma ramp descriptor sets.
  VkWriteDescriptorSet gamma_ramp_write_descriptor_set;
  gamma_ramp_write_descriptor_set.sType =
      VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  gamma_ramp_write_descriptor_set.pNext = nullptr;
  gamma_ramp_write_descriptor_set.dstBinding = 0;
  gamma_ramp_write_descriptor_set.dstArrayElement = 0;
  gamma_ramp_write_descriptor_set.descriptorCount = 1;
  gamma_ramp_write_descriptor_set.descriptorType =
      VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
  gamma_ramp_write_descriptor_set.pImageInfo = nullptr;
  gamma_ramp_write_descriptor_set.pBufferInfo = nullptr;
  for (uint32_t i = 0; i < gamma_ramp_buffer_view_count; ++i) {
    gamma_ramp_write_descriptor_set.dstSet = swap_descriptors_gamma_ramp_[i];
    gamma_ramp_write_descriptor_set.pTexelBufferView =
        &gamma_ramp_buffer_views_[i];
    dfn.vkUpdateDescriptorSets(device, 1, &gamma_ramp_write_descriptor_set, 0,
                               nullptr);
  }

  // Gamma ramp application pipeline layout.
  std::array<VkDescriptorSetLayout, kSwapApplyGammaDescriptorSetCount>
      swap_apply_gamma_descriptor_set_layouts{};
  swap_apply_gamma_descriptor_set_layouts[kSwapApplyGammaDescriptorSetRamp] =
      swap_descriptor_set_layout_uniform_texel_buffer_;
  swap_apply_gamma_descriptor_set_layouts[kSwapApplyGammaDescriptorSetSource] =
      swap_descriptor_set_layout_sampled_image_;
  VkPipelineLayoutCreateInfo swap_apply_gamma_pipeline_layout_create_info;
  swap_apply_gamma_pipeline_layout_create_info.sType =
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  swap_apply_gamma_pipeline_layout_create_info.pNext = nullptr;
  swap_apply_gamma_pipeline_layout_create_info.flags = 0;
  swap_apply_gamma_pipeline_layout_create_info.setLayoutCount =
      uint32_t(swap_apply_gamma_descriptor_set_layouts.size());
  swap_apply_gamma_pipeline_layout_create_info.pSetLayouts =
      swap_apply_gamma_descriptor_set_layouts.data();
  swap_apply_gamma_pipeline_layout_create_info.pushConstantRangeCount = 0;
  swap_apply_gamma_pipeline_layout_create_info.pPushConstantRanges = nullptr;
  if (dfn.vkCreatePipelineLayout(
          device, &swap_apply_gamma_pipeline_layout_create_info, nullptr,
          &swap_apply_gamma_pipeline_layout_) != VK_SUCCESS) {
    XELOGE("Failed to create the gamma ramp application pipeline layout");
    return false;
  }

  // Gamma application render pass. Doesn't make assumptions about outer usage
  // (explicit barriers must be used instead) for simplicity of use in different
  // scenarios with different pipelines.
  VkAttachmentDescription swap_apply_gamma_render_pass_attachment;
  swap_apply_gamma_render_pass_attachment.flags = 0;
  swap_apply_gamma_render_pass_attachment.format =
      ui::vulkan::VulkanPresenter::kGuestOutputFormat;
  swap_apply_gamma_render_pass_attachment.samples = VK_SAMPLE_COUNT_1_BIT;
  swap_apply_gamma_render_pass_attachment.loadOp =
      VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  swap_apply_gamma_render_pass_attachment.storeOp =
      VK_ATTACHMENT_STORE_OP_STORE;
  swap_apply_gamma_render_pass_attachment.stencilLoadOp =
      VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  swap_apply_gamma_render_pass_attachment.stencilStoreOp =
      VK_ATTACHMENT_STORE_OP_DONT_CARE;
  swap_apply_gamma_render_pass_attachment.initialLayout =
      VK_IMAGE_LAYOUT_UNDEFINED;
  swap_apply_gamma_render_pass_attachment.finalLayout =
      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  VkAttachmentReference swap_apply_gamma_render_pass_color_attachment;
  swap_apply_gamma_render_pass_color_attachment.attachment = 0;
  swap_apply_gamma_render_pass_color_attachment.layout =
      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  VkSubpassDescription swap_apply_gamma_render_pass_subpass = {};
  swap_apply_gamma_render_pass_subpass.pipelineBindPoint =
      VK_PIPELINE_BIND_POINT_GRAPHICS;
  swap_apply_gamma_render_pass_subpass.colorAttachmentCount = 1;
  swap_apply_gamma_render_pass_subpass.pColorAttachments =
      &swap_apply_gamma_render_pass_color_attachment;
  VkSubpassDependency swap_apply_gamma_render_pass_dependencies[2];
  for (uint32_t i = 0; i < 2; ++i) {
    VkSubpassDependency& swap_apply_gamma_render_pass_dependency =
        swap_apply_gamma_render_pass_dependencies[i];
    swap_apply_gamma_render_pass_dependency.srcSubpass =
        i ? 0 : VK_SUBPASS_EXTERNAL;
    swap_apply_gamma_render_pass_dependency.dstSubpass =
        i ? VK_SUBPASS_EXTERNAL : 0;
    swap_apply_gamma_render_pass_dependency.srcStageMask =
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    swap_apply_gamma_render_pass_dependency.dstStageMask =
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    swap_apply_gamma_render_pass_dependency.srcAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    swap_apply_gamma_render_pass_dependency.dstAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    swap_apply_gamma_render_pass_dependency.dependencyFlags =
        VK_DEPENDENCY_BY_REGION_BIT;
  }
  VkRenderPassCreateInfo swap_apply_gamma_render_pass_create_info;
  swap_apply_gamma_render_pass_create_info.sType =
      VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  swap_apply_gamma_render_pass_create_info.pNext = nullptr;
  swap_apply_gamma_render_pass_create_info.flags = 0;
  swap_apply_gamma_render_pass_create_info.attachmentCount = 1;
  swap_apply_gamma_render_pass_create_info.pAttachments =
      &swap_apply_gamma_render_pass_attachment;
  swap_apply_gamma_render_pass_create_info.subpassCount = 1;
  swap_apply_gamma_render_pass_create_info.pSubpasses =
      &swap_apply_gamma_render_pass_subpass;
  swap_apply_gamma_render_pass_create_info.dependencyCount =
      uint32_t(xe::countof(swap_apply_gamma_render_pass_dependencies));
  swap_apply_gamma_render_pass_create_info.pDependencies =
      swap_apply_gamma_render_pass_dependencies;
  if (dfn.vkCreateRenderPass(device, &swap_apply_gamma_render_pass_create_info,
                             nullptr,
                             &swap_apply_gamma_render_pass_) != VK_SUCCESS) {
    XELOGE("Failed to create the gamma ramp application render pass");
    return false;
  }

  // Gamma ramp application pipeline.
  // Using a graphics pipeline, not a compute one, because storage image support
  // is optional for VK_FORMAT_A2B10G10R10_UNORM_PACK32.

  enum SwapApplyGammaPixelShader {
    kSwapApplyGammaPixelShader256EntryTable,
    kSwapApplyGammaPixelShaderPWL,

    kSwapApplyGammaPixelShaderCount,
  };
  std::array<VkShaderModule, kSwapApplyGammaPixelShaderCount>
      swap_apply_gamma_pixel_shaders{};
  bool swap_apply_gamma_pixel_shaders_created =
      (swap_apply_gamma_pixel_shaders[kSwapApplyGammaPixelShader256EntryTable] =
           ui::vulkan::util::CreateShaderModule(
               vulkan_device, shaders::apply_gamma_table_ps,
               sizeof(shaders::apply_gamma_table_ps))) != VK_NULL_HANDLE &&
      (swap_apply_gamma_pixel_shaders[kSwapApplyGammaPixelShaderPWL] =
           ui::vulkan::util::CreateShaderModule(
               vulkan_device, shaders::apply_gamma_pwl_ps,
               sizeof(shaders::apply_gamma_pwl_ps))) != VK_NULL_HANDLE;
  if (!swap_apply_gamma_pixel_shaders_created) {
    XELOGE("Failed to create the gamma ramp application pixel shader modules");
    for (VkShaderModule swap_apply_gamma_pixel_shader :
         swap_apply_gamma_pixel_shaders) {
      if (swap_apply_gamma_pixel_shader != VK_NULL_HANDLE) {
        dfn.vkDestroyShaderModule(device, swap_apply_gamma_pixel_shader,
                                  nullptr);
      }
    }
    return false;
  }

  VkPipelineShaderStageCreateInfo swap_apply_gamma_pipeline_stages[2];
  swap_apply_gamma_pipeline_stages[0].sType =
      VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  swap_apply_gamma_pipeline_stages[0].pNext = nullptr;
  swap_apply_gamma_pipeline_stages[0].flags = 0;
  swap_apply_gamma_pipeline_stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  swap_apply_gamma_pipeline_stages[0].module =
      ui::vulkan::util::CreateShaderModule(vulkan_device,
                                           shaders::fullscreen_cw_vs,
                                           sizeof(shaders::fullscreen_cw_vs));
  if (swap_apply_gamma_pipeline_stages[0].module == VK_NULL_HANDLE) {
    XELOGE("Failed to create the gamma ramp application vertex shader module");
    for (VkShaderModule swap_apply_gamma_pixel_shader :
         swap_apply_gamma_pixel_shaders) {
      assert_true(swap_apply_gamma_pixel_shader != VK_NULL_HANDLE);
      dfn.vkDestroyShaderModule(device, swap_apply_gamma_pixel_shader, nullptr);
    }
  }
  swap_apply_gamma_pipeline_stages[0].pName = "main";
  swap_apply_gamma_pipeline_stages[0].pSpecializationInfo = nullptr;
  swap_apply_gamma_pipeline_stages[1].sType =
      VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  swap_apply_gamma_pipeline_stages[1].pNext = nullptr;
  swap_apply_gamma_pipeline_stages[1].flags = 0;
  swap_apply_gamma_pipeline_stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  // The fragment shader module will be specified later.
  swap_apply_gamma_pipeline_stages[1].pName = "main";
  swap_apply_gamma_pipeline_stages[1].pSpecializationInfo = nullptr;

  VkPipelineVertexInputStateCreateInfo
      swap_apply_gamma_pipeline_vertex_input_state = {};
  swap_apply_gamma_pipeline_vertex_input_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

  VkPipelineInputAssemblyStateCreateInfo
      swap_apply_gamma_pipeline_input_assembly_state;
  swap_apply_gamma_pipeline_input_assembly_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  swap_apply_gamma_pipeline_input_assembly_state.pNext = nullptr;
  swap_apply_gamma_pipeline_input_assembly_state.flags = 0;
  swap_apply_gamma_pipeline_input_assembly_state.topology =
      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  swap_apply_gamma_pipeline_input_assembly_state.primitiveRestartEnable =
      VK_FALSE;

  VkPipelineViewportStateCreateInfo swap_apply_gamma_pipeline_viewport_state;
  swap_apply_gamma_pipeline_viewport_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  swap_apply_gamma_pipeline_viewport_state.pNext = nullptr;
  swap_apply_gamma_pipeline_viewport_state.flags = 0;
  swap_apply_gamma_pipeline_viewport_state.viewportCount = 1;
  swap_apply_gamma_pipeline_viewport_state.pViewports = nullptr;
  swap_apply_gamma_pipeline_viewport_state.scissorCount = 1;
  swap_apply_gamma_pipeline_viewport_state.pScissors = nullptr;

  VkPipelineRasterizationStateCreateInfo
      swap_apply_gamma_pipeline_rasterization_state = {};
  swap_apply_gamma_pipeline_rasterization_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  swap_apply_gamma_pipeline_rasterization_state.polygonMode =
      VK_POLYGON_MODE_FILL;
  swap_apply_gamma_pipeline_rasterization_state.cullMode = VK_CULL_MODE_NONE;
  swap_apply_gamma_pipeline_rasterization_state.frontFace =
      VK_FRONT_FACE_CLOCKWISE;
  swap_apply_gamma_pipeline_rasterization_state.lineWidth = 1.0f;

  VkPipelineMultisampleStateCreateInfo
      swap_apply_gamma_pipeline_multisample_state = {};
  swap_apply_gamma_pipeline_multisample_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  swap_apply_gamma_pipeline_multisample_state.rasterizationSamples =
      VK_SAMPLE_COUNT_1_BIT;

  VkPipelineColorBlendAttachmentState
      swap_apply_gamma_pipeline_color_blend_attachment_state = {};
  swap_apply_gamma_pipeline_color_blend_attachment_state.colorWriteMask =
      VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  VkPipelineColorBlendStateCreateInfo
      swap_apply_gamma_pipeline_color_blend_state = {};
  swap_apply_gamma_pipeline_color_blend_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  swap_apply_gamma_pipeline_color_blend_state.attachmentCount = 1;
  swap_apply_gamma_pipeline_color_blend_state.pAttachments =
      &swap_apply_gamma_pipeline_color_blend_attachment_state;

  static const VkDynamicState kSwapApplyGammaPipelineDynamicStates[] = {
      VK_DYNAMIC_STATE_VIEWPORT,
      VK_DYNAMIC_STATE_SCISSOR,
  };
  VkPipelineDynamicStateCreateInfo swap_apply_gamma_pipeline_dynamic_state;
  swap_apply_gamma_pipeline_dynamic_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  swap_apply_gamma_pipeline_dynamic_state.pNext = nullptr;
  swap_apply_gamma_pipeline_dynamic_state.flags = 0;
  swap_apply_gamma_pipeline_dynamic_state.dynamicStateCount =
      uint32_t(xe::countof(kSwapApplyGammaPipelineDynamicStates));
  swap_apply_gamma_pipeline_dynamic_state.pDynamicStates =
      kSwapApplyGammaPipelineDynamicStates;

  VkGraphicsPipelineCreateInfo swap_apply_gamma_pipeline_create_info;
  swap_apply_gamma_pipeline_create_info.sType =
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  swap_apply_gamma_pipeline_create_info.pNext = nullptr;
  swap_apply_gamma_pipeline_create_info.flags = 0;
  swap_apply_gamma_pipeline_create_info.stageCount =
      uint32_t(xe::countof(swap_apply_gamma_pipeline_stages));
  swap_apply_gamma_pipeline_create_info.pStages =
      swap_apply_gamma_pipeline_stages;
  swap_apply_gamma_pipeline_create_info.pVertexInputState =
      &swap_apply_gamma_pipeline_vertex_input_state;
  swap_apply_gamma_pipeline_create_info.pInputAssemblyState =
      &swap_apply_gamma_pipeline_input_assembly_state;
  swap_apply_gamma_pipeline_create_info.pTessellationState = nullptr;
  swap_apply_gamma_pipeline_create_info.pViewportState =
      &swap_apply_gamma_pipeline_viewport_state;
  swap_apply_gamma_pipeline_create_info.pRasterizationState =
      &swap_apply_gamma_pipeline_rasterization_state;
  swap_apply_gamma_pipeline_create_info.pMultisampleState =
      &swap_apply_gamma_pipeline_multisample_state;
  swap_apply_gamma_pipeline_create_info.pDepthStencilState = nullptr;
  swap_apply_gamma_pipeline_create_info.pColorBlendState =
      &swap_apply_gamma_pipeline_color_blend_state;
  swap_apply_gamma_pipeline_create_info.pDynamicState =
      &swap_apply_gamma_pipeline_dynamic_state;
  swap_apply_gamma_pipeline_create_info.layout =
      swap_apply_gamma_pipeline_layout_;
  swap_apply_gamma_pipeline_create_info.renderPass =
      swap_apply_gamma_render_pass_;
  swap_apply_gamma_pipeline_create_info.subpass = 0;
  swap_apply_gamma_pipeline_create_info.basePipelineHandle = VK_NULL_HANDLE;
  swap_apply_gamma_pipeline_create_info.basePipelineIndex = -1;
  swap_apply_gamma_pipeline_stages[1].module =
      swap_apply_gamma_pixel_shaders[kSwapApplyGammaPixelShader256EntryTable];
  VkResult swap_apply_gamma_pipeline_256_entry_table_create_result =
      dfn.vkCreateGraphicsPipelines(
          device, VK_NULL_HANDLE, 1, &swap_apply_gamma_pipeline_create_info,
          nullptr, &swap_apply_gamma_256_entry_table_pipeline_);
  swap_apply_gamma_pipeline_stages[1].module =
      swap_apply_gamma_pixel_shaders[kSwapApplyGammaPixelShaderPWL];
  VkResult swap_apply_gamma_pipeline_pwl_create_result =
      dfn.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1,
                                    &swap_apply_gamma_pipeline_create_info,
                                    nullptr, &swap_apply_gamma_pwl_pipeline_);
  dfn.vkDestroyShaderModule(device, swap_apply_gamma_pipeline_stages[0].module,
                            nullptr);
  for (VkShaderModule swap_apply_gamma_pixel_shader :
       swap_apply_gamma_pixel_shaders) {
    assert_true(swap_apply_gamma_pixel_shader != VK_NULL_HANDLE);
    dfn.vkDestroyShaderModule(device, swap_apply_gamma_pixel_shader, nullptr);
  }
  if (swap_apply_gamma_pipeline_256_entry_table_create_result != VK_SUCCESS ||
      swap_apply_gamma_pipeline_pwl_create_result != VK_SUCCESS) {
    XELOGE("Failed to create the gamma ramp application pipelines");
    return false;
  }

  // Just not to expose uninitialized memory.
  std::memset(&system_constants_, 0, sizeof(system_constants_));

  // XeniaDestiny: occlusion query pool for Xenos viz queries.
  {
    VkQueryPoolCreateInfo query_pool_create_info = {
        VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    query_pool_create_info.queryType = VK_QUERY_TYPE_OCCLUSION;
    query_pool_create_info.queryCount = kXdrVizQuerySlots;
    if (dfn.vkCreateQueryPool(device, &query_pool_create_info, nullptr,
                              &xdr_viz_query_pool_) != VK_SUCCESS) {
      XELOGW("XDR: no occlusion query pool, viz queries stay visible");
      xdr_viz_query_pool_ = VK_NULL_HANDLE;
    }
    std::memset(xdr_viz_last_visible_, -1, sizeof(xdr_viz_last_visible_));
    XELOGI("XDR: viz host occlusion queries {} (pool {} slots)",
           xdr_viz_query_pool_ != VK_NULL_HANDLE ? "available" : "off",
           kXdrVizQuerySlots);
  }

  return true;
}

void VulkanCommandProcessor::ShutdownContext() {
  AwaitAllQueueOperationsCompletion();

  // XeniaDestiny (DP-2): a stream left open (device lost) is dropped.
  if (deferred_command_buffer_.xdr_streaming()) {
    deferred_command_buffer_.XdrStreamFinish(true);
    command_buffers_writable_.push_back(xdr_stream_command_buffer_);
  }
  deferred_command_buffer_.XdrStopThread();

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  DestroyScratchBuffer();

  // XeniaDestiny
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyQueryPool, device,
                                         xdr_viz_query_pool_);
  xdr_viz_slots_.clear();
  xdr_viz_instances_.clear();
  if (xdr_rbk_ring_mapping_) {
    dfn.vkUnmapMemory(device, xdr_rbk_ring_memory_);
    xdr_rbk_ring_mapping_ = nullptr;
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device,
                                         xdr_rbk_ring_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device,
                                         xdr_rbk_ring_memory_);
  xdr_rbk_pending_.clear();
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device,
                                         xdr_rbk_buffer_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device,
                                         xdr_rbk_memory_);
  xdr_rbk_size_ = 0;

  for (SwapFramebuffer& swap_framebuffer : swap_framebuffers_) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyFramebuffer, device,
                                           swap_framebuffer.framebuffer);
  }

  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device,
                                         swap_apply_gamma_pwl_pipeline_);
  ui::vulkan::util::DestroyAndNullHandle(
      dfn.vkDestroyPipeline, device,
      swap_apply_gamma_256_entry_table_pipeline_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyRenderPass, device,
                                         swap_apply_gamma_render_pass_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                         swap_apply_gamma_pipeline_layout_);

  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device,
                                         swap_descriptor_pool_);

  ui::vulkan::util::DestroyAndNullHandle(
      dfn.vkDestroyDescriptorSetLayout, device,
      swap_descriptor_set_layout_uniform_texel_buffer_);
  ui::vulkan::util::DestroyAndNullHandle(
      dfn.vkDestroyDescriptorSetLayout, device,
      swap_descriptor_set_layout_sampled_image_);
  for (VkBufferView& gamma_ramp_buffer_view : gamma_ramp_buffer_views_) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBufferView, device,
                                           gamma_ramp_buffer_view);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device,
                                         gamma_ramp_upload_buffer_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device,
                                         gamma_ramp_upload_buffer_memory_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device,
                                         gamma_ramp_buffer_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device,
                                         gamma_ramp_buffer_memory_);

  ui::vulkan::util::DestroyAndNullHandle(
      dfn.vkDestroyDescriptorPool, device,
      shared_memory_and_edram_descriptor_pool_);

  texture_cache_.reset();

  pipeline_cache_.reset();

  render_target_cache_.reset();

  primitive_processor_.reset();

  shared_memory_.reset();

  ClearTransientDescriptorPools();

  for (const auto& pipeline_layout_pair : pipeline_layouts_) {
    dfn.vkDestroyPipelineLayout(
        device, pipeline_layout_pair.second.GetPipelineLayout(), nullptr);
  }
  pipeline_layouts_.clear();
  for (const auto& descriptor_set_layout_pair :
       descriptor_set_layouts_textures_) {
    dfn.vkDestroyDescriptorSetLayout(device, descriptor_set_layout_pair.second,
                                     nullptr);
  }
  descriptor_set_layouts_textures_.clear();

  ui::vulkan::util::DestroyAndNullHandle(
      dfn.vkDestroyDescriptorSetLayout, device,
      descriptor_set_layout_shared_memory_and_edram_);
  for (VkDescriptorSetLayout& descriptor_set_layout_single_transient :
       descriptor_set_layouts_single_transient_) {
    ui::vulkan::util::DestroyAndNullHandle(
        dfn.vkDestroyDescriptorSetLayout, device,
        descriptor_set_layout_single_transient);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout,
                                         device,
                                         descriptor_set_layout_constants_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout,
                                         device, descriptor_set_layout_empty_);

  uniform_buffer_pool_.reset();

  sparse_bind_wait_stage_mask_ = 0;
  sparse_buffer_binds_.clear();
  sparse_memory_binds_.clear();

  deferred_command_buffer_.Reset();
  for (const auto& command_buffer_pair : command_buffers_submitted_) {
    dfn.vkDestroyCommandPool(device, command_buffer_pair.second.pool, nullptr);
  }
  command_buffers_submitted_.clear();
  for (const CommandBuffer& command_buffer : command_buffers_writable_) {
    dfn.vkDestroyCommandPool(device, command_buffer.pool, nullptr);
  }
  command_buffers_writable_.clear();

  for (const auto& destroy_pair : destroy_framebuffers_) {
    dfn.vkDestroyFramebuffer(device, destroy_pair.second, nullptr);
  }
  destroy_framebuffers_.clear();
  for (const auto& destroy_pair : destroy_buffers_) {
    dfn.vkDestroyBuffer(device, destroy_pair.second, nullptr);
  }
  destroy_buffers_.clear();
  for (const auto& destroy_pair : destroy_memory_) {
    dfn.vkFreeMemory(device, destroy_pair.second, nullptr);
  }
  destroy_memory_.clear();

  std::memset(closed_frame_submissions_, 0, sizeof(closed_frame_submissions_));
  frame_completed_ = 0;
  frame_current_ = 1;
  frame_open_ = false;

  for (const auto& semaphore : submissions_in_flight_semaphores_) {
    dfn.vkDestroySemaphore(device, semaphore.second, nullptr);
  }
  submissions_in_flight_semaphores_.clear();
  current_submission_wait_stage_masks_.clear();
  for (VkSemaphore semaphore : current_submission_wait_semaphores_) {
    dfn.vkDestroySemaphore(device, semaphore, nullptr);
  }
  current_submission_wait_semaphores_.clear();
  submission_open_ = false;

  for (VkSemaphore semaphore : semaphores_free_) {
    dfn.vkDestroySemaphore(device, semaphore, nullptr);
  }
  semaphores_free_.clear();

  device_lost_ = false;

  CommandProcessor::ShutdownContext();
}

void VulkanCommandProcessor::WriteRegister(uint32_t index, uint32_t value) {
  CommandProcessor::WriteRegister(index, value);

  if (index >= XE_GPU_REG_SHADER_CONSTANT_000_X &&
      index <= XE_GPU_REG_SHADER_CONSTANT_511_W) {
    if (frame_open_) {
      uint32_t float_constant_index =
          (index - XE_GPU_REG_SHADER_CONSTANT_000_X) >> 2;
      if (float_constant_index >= 256) {
        float_constant_index -= 256;
        if (current_float_constant_map_pixel_[float_constant_index >> 6] &
            (1ull << (float_constant_index & 63))) {
          current_constant_buffers_up_to_date_ &= ~(
              UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFloatPixel);
        }
      } else {
        if (current_float_constant_map_vertex_[float_constant_index >> 6] &
            (1ull << (float_constant_index & 63))) {
          current_constant_buffers_up_to_date_ &= ~(
              UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFloatVertex);
        }
      }
    }
  } else if (index >= XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031 &&
             index <= XE_GPU_REG_SHADER_CONSTANT_LOOP_31) {
    current_constant_buffers_up_to_date_ &=
        ~(UINT32_C(1) << SpirvShaderTranslator::kConstantBufferBoolLoop);
  } else if (index >= XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 &&
             index <= XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5) {
    current_constant_buffers_up_to_date_ &=
        ~(UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFetch);
    if (texture_cache_) {
      texture_cache_->TextureFetchConstantWritten(
          (index - XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0) / 6);
    }
  }
}

// XeniaDestiny (DP-1, research/perf/NOTES_DP.md): a plain range is stored at
// once, then WriteRegister's constant tracking is applied to the whole range:
// the float constant buffers go stale if any written constant is used by the
// current shaders, the bool / loop and fetch buffers on any write, and each
// fetch constant written marks its texture binding out of sync.
void VulkanCommandProcessor::WriteRegisterRange(uint32_t first,
                                                const uint32_t* values,
                                                uint32_t count) {
  uint32_t end = first + count;
  if (!cvars::xdr_register_bulk || !count || end < first ||
      !XdrRegisterRangeIsPlain(first, end)) {
    CommandProcessor::WriteRegisterRange(first, values, count);
    return;
  }
  XdrStoreRegisterRange(first, values, count);
  uint32_t last = end - 1;
  auto overlap = [first, last](uint32_t lo, uint32_t hi, uint32_t& from,
                               uint32_t& to) {
    if (first > hi || last < lo) {
      return false;
    }
    from = std::max(first, lo) - lo;
    to = std::min(last, hi) - lo;
    return true;
  };
  // Whether a constant in [from, to] (inclusive, 0-255) is in the map.
  auto any_used = [](const uint64_t* map, uint32_t from, uint32_t to) {
    for (uint32_t word = from >> 6; word <= (to >> 6); ++word) {
      uint64_t mask = ~uint64_t(0);
      if (word == (from >> 6)) {
        mask &= ~uint64_t(0) << (from & 63);
      }
      if (word == (to >> 6)) {
        mask &= ~uint64_t(0) >> (63 - (to & 63));
      }
      if (map[word] & mask) {
        return true;
      }
    }
    return false;
  };
  uint32_t from, to;
  if (overlap(XE_GPU_REG_SHADER_CONSTANT_000_X,
              XE_GPU_REG_SHADER_CONSTANT_511_W, from, to)) {
    if (frame_open_) {
      uint32_t constant_from = from >> 2, constant_to = to >> 2;
      if (constant_from < 256 &&
          any_used(current_float_constant_map_vertex_, constant_from,
                   std::min(constant_to, uint32_t(255)))) {
        current_constant_buffers_up_to_date_ &= ~(
            UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFloatVertex);
      }
      if (constant_to >= 256 &&
          any_used(current_float_constant_map_pixel_,
                   std::max(constant_from, uint32_t(256)) - 256,
                   constant_to - 256)) {
        current_constant_buffers_up_to_date_ &= ~(
            UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFloatPixel);
      }
    }
  }
  if (overlap(XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031,
              XE_GPU_REG_SHADER_CONSTANT_LOOP_31, from, to)) {
    current_constant_buffers_up_to_date_ &=
        ~(UINT32_C(1) << SpirvShaderTranslator::kConstantBufferBoolLoop);
  }
  if (overlap(XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0,
              XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5, from, to)) {
    current_constant_buffers_up_to_date_ &=
        ~(UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFetch);
    if (texture_cache_) {
      for (uint32_t fetch = from / 6; fetch <= to / 6; ++fetch) {
        texture_cache_->TextureFetchConstantWritten(fetch);
      }
    }
  }
}

void VulkanCommandProcessor::SparseBindBuffer(
    VkBuffer buffer, uint32_t bind_count, const VkSparseMemoryBind* binds,
    VkPipelineStageFlags wait_stage_mask) {
  if (!bind_count) {
    return;
  }
  SparseBufferBind& buffer_bind = sparse_buffer_binds_.emplace_back();
  buffer_bind.buffer = buffer;
  buffer_bind.bind_offset = sparse_memory_binds_.size();
  buffer_bind.bind_count = bind_count;
  sparse_memory_binds_.reserve(sparse_memory_binds_.size() + bind_count);
  sparse_memory_binds_.insert(sparse_memory_binds_.end(), binds,
                              binds + bind_count);
  sparse_bind_wait_stage_mask_ |= wait_stage_mask;
}

void VulkanCommandProcessor::OnGammaRamp256EntryTableValueWritten() {
  gamma_ramp_256_entry_table_current_frame_ = UINT32_MAX;
}

void VulkanCommandProcessor::OnGammaRampPWLValueWritten() {
  gamma_ramp_pwl_current_frame_ = UINT32_MAX;
}

void VulkanCommandProcessor::IssueSwap(uint32_t frontbuffer_ptr,
                                       uint32_t frontbuffer_width,
                                       uint32_t frontbuffer_height) {
  SCOPE_profile_cpu_f("gpu");

  // XeniaDestiny: frame hitch log - a guest swap 50 ms or more after the
  // previous one (30 fps = 33.3 ms) logs its gap, capped at 5000 lines. The
  // measure for first-use stalls (shader / pipeline storage, FINDINGS X110).
  {
    uint64_t xdr_swap_ticks = Clock::QueryHostTickCount();
    ++xdr_swap_count_;
    if (xdr_last_swap_ticks_) {
      uint64_t xdr_gap_ms = (xdr_swap_ticks - xdr_last_swap_ticks_) * 1000 /
                            Clock::QueryHostTickFrequency();
      if (xdr_gap_ms >= 50 && xdr_hitch_lines_ < 5000) {
        ++xdr_hitch_lines_;
        XELOGI("XDR: hitch {} ms before swap {}", xdr_gap_ms, xdr_swap_count_);
      }
      if (cvars::xdr_frame_stats_frames) {
        // XeniaDestiny (VRAM-2): the swap intervals in 0.5 ms bins.
        uint64_t xdr_gap_us = (xdr_swap_ticks - xdr_last_swap_ticks_) *
                              1000000 / Clock::QueryHostTickFrequency();
        ++xdr_frame_hist_[std::min<uint64_t>(xdr_gap_us / 500,
                                             kXdrFrameBins - 1)];
        xdr_frame_max_us_ = std::max(xdr_frame_max_us_, xdr_gap_us);
        if (!(xdr_swap_count_ % cvars::xdr_frame_stats_frames)) {
          XdrLogFrameStats();
        }
      }
      if (xdr_gap_ms >= 100 && xdr_hitch_lines_ <= 5000) {
        // XeniaDestiny (SC-B): where the frame's time went on this thread.
        const XdrFrameStats& f = XdrFrame();
        uint64_t freq = Clock::QueryHostTickFrequency();
        XELOGI(
            "XDR: hitch-why: swap {}: pipelines-wait {} ms, translate {} ms, draw-time creations {}, textures uploaded {}/{} in {} ms, resolves {}, readbacks {} in {} ms, submissions {}",
            xdr_swap_count_, f.pipeline_wait_ticks * 1000 / freq,
            f.translate_ticks * 1000 / freq, f.draw_creations, f.texture_bytes,
            f.texture_count, f.texture_ticks * 1000 / freq, f.resolves,
            f.readbacks, f.readback_ticks * 1000 / freq, f.submissions);
      }
    }
    xdr_last_swap_ticks_ = xdr_swap_ticks;
    if (cvars::xdr_vram_log && !(xdr_swap_count_ % cvars::xdr_vram_log)) {
      XdrLogVram();  // XeniaDestiny (XTC-FPS)
    }
    // XeniaDestiny (VRAM-1): the frame number for the idle times, and the
    // trim at this frame's end every 300 frames.
    render_target_cache_->XdrSetFrame(uint32_t(xdr_swap_count_));
    texture_cache_->XdrSetFrame(uint32_t(xdr_swap_count_));
    if (cvars::xdr_vram_trim && !(xdr_swap_count_ % 300)) {
      XdrCheckVramPrune();
    }
    if (!cvars::xdr_vram_log && cvars::xdr_vram_report_frames &&
        !(xdr_swap_count_ % cvars::xdr_vram_report_frames) &&
        xdr_vram_report_lines_ < 100) {
      ++xdr_vram_report_lines_;
      XdrLogVram();
    }
    if (cvars::xdr_vram_report_frames && !(xdr_swap_count_ % 300)) {
      // XeniaDestiny (VRAM-1): over the budget, the driver moves allocations
      // to system memory (XF-9: a persistent GPU slowdown).
      uint64_t usage, budget;
      if (XdrQueryLocalBudget(usage, budget) && budget) {
        bool over = usage > budget;
        if (over != xdr_vram_over_budget_ && xdr_vram_budget_lines_ < 20) {
          ++xdr_vram_budget_lines_;
          XELOGW("XDR: vram {} budget at swap {}: {} / {} MB", over ? "OVER" : "back under",
                 xdr_swap_count_, usage >> 20, budget >> 20);
        }
        xdr_vram_over_budget_ = over;
      }
    }
    xe::apu::xdr_audio::OnSwap(XdrFrame().draws);  // XeniaDestiny (AU2): no-op without XDR_AUDIO_DIAG
    XdrFrame() = XdrFrameStats();
    XdrFrame().swap = xdr_swap_count_;
  }

  // XeniaDestiny: deliver finished query results and resolve readbacks.
  XdrVizHarvest();
  {
    XdrFrame().readbacks += xdr_rbk_pending_.size();
    uint64_t xdr_rb0 = Clock::QueryHostTickCount();
    XdrRbkHarvest();
    XdrFrame().readback_ticks += Clock::QueryHostTickCount() - xdr_rb0;
  }

  ui::Presenter* presenter = graphics_system_->presenter();
  if (!presenter) {
    return;
  }

  // In case the swap command is the only one in the frame.
  if (!BeginSubmission(true)) {
    return;
  }

  {
    // XeniaDestiny: diagnostics (black-screen investigation). With env
    // XDR_READBACK_SWAP=<n>, at swap n the GPU shared memory (what the GPU
    // sees and what resolves wrote) is read back for the front buffer and for
    // the ranges in XDR_READBACK_RANGES ("addr:size,addr:size", hex), and
    // written to $XDR_DUMP_DIR/gpumem_<addr>.bin with a stats log line.
    static uint32_t xdr_rb_count = 0;
    static const uint32_t xdr_rb_swap = [] {
      const char* e = std::getenv("XDR_READBACK_SWAP");
      return e ? uint32_t(std::strtoul(e, nullptr, 10)) : 0u;
    }();
    ++xdr_rb_count;
    if (xdr_rb_swap && xdr_rb_count == xdr_rb_swap) {
      std::vector<std::pair<uint32_t, uint32_t>> ranges;
      ranges.emplace_back(frontbuffer_ptr & 0x1FFFFFFF, 0x398000);
      if (const char* e = std::getenv("XDR_READBACK_RANGES")) {
        std::string s(e);
        size_t pos = 0;
        while (pos < s.size()) {
          size_t comma = s.find(',', pos);
          std::string item =
              s.substr(pos, comma == std::string::npos ? std::string::npos
                                                       : comma - pos);
          size_t colon = item.find(':');
          if (colon != std::string::npos) {
            ranges.emplace_back(
                uint32_t(std::strtoul(item.c_str(), nullptr, 16)) & 0x1FFFFFFF,
                uint32_t(std::strtoul(item.c_str() + colon + 1, nullptr, 16)));
          }
          if (comma == std::string::npos) {
            break;
          }
          pos = comma + 1;
        }
      }
      const char* dump_dir = std::getenv("XDR_DUMP_DIR");
      const ui::vulkan::VulkanDevice* const rb_device = GetVulkanDevice();
      const ui::vulkan::VulkanDevice::Functions& rb_dfn =
          rb_device->functions();
      for (const auto& range : ranges) {
        VkBuffer rb_buffer;
        VkDeviceMemory rb_memory;
        if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
                rb_device, range.second, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                ui::vulkan::util::MemoryPurpose::kReadback, rb_buffer,
                rb_memory)) {
          XELOGE("XDR: readback buffer creation failed");
          continue;
        }
        BeginSubmission(true);
        shared_memory_->Use(VulkanSharedMemory::Usage::kRead);
        SubmitBarriers(true);
        VkBufferCopy* rb_region = deferred_command_buffer_.CmdCopyBufferEmplace(
            shared_memory_->buffer(), rb_buffer, 1);
        rb_region->srcOffset = range.first;
        rb_region->dstOffset = 0;
        rb_region->size = range.second;
        PushBufferMemoryBarrier(rb_buffer, 0, VK_WHOLE_SIZE,
                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_HOST_BIT,
                                VK_ACCESS_TRANSFER_WRITE_BIT,
                                VK_ACCESS_HOST_READ_BIT);
        SubmitBarriers(true);
        EndSubmission(false);
        AwaitAllQueueOperationsCompletion();
        void* rb_mapping;
        if (rb_dfn.vkMapMemory(rb_device->device(), rb_memory, 0,
                               VK_WHOLE_SIZE, 0,
                               &rb_mapping) == VK_SUCCESS) {
          const uint8_t* p = reinterpret_cast<const uint8_t*>(rb_mapping);
          uint32_t nonzero = 0, maxv = 0;
          for (uint32_t i = 0; i < range.second; ++i) {
            nonzero += p[i] != 0;
            maxv = std::max(maxv, uint32_t(p[i]));
          }
          XELOGI("XDR: readback swap #{} gpu {:08X}+{:X}: nonzero bytes {} max {}",
                 xdr_rb_count, range.first, range.second, nonzero, maxv);
          if (dump_dir) {
            std::string path = fmt::format("{}/gpumem_{:08X}.bin", dump_dir,
                                           range.first);
            if (FILE* f = std::fopen(path.c_str(), "wb")) {
              std::fwrite(p, 1, range.second, f);
              std::fclose(f);
            }
          }
          rb_dfn.vkUnmapMemory(rb_device->device(), rb_memory);
        }
        rb_dfn.vkDestroyBuffer(rb_device->device(), rb_buffer, nullptr);
        rb_dfn.vkFreeMemory(rb_device->device(), rb_memory, nullptr);
      }
      if (!BeginSubmission(true)) {
        return;
      }
    }
  }

  // Obtaining the actual front buffer size to pass to RefreshGuestOutput,
  // resolution-scaled if it's a resolve destination, or not otherwise.
  uint32_t frontbuffer_width_scaled, frontbuffer_height_scaled;
  xenos::TextureFormat frontbuffer_format;
  VkImageView swap_texture_view = texture_cache_->RequestSwapTexture(
      frontbuffer_width_scaled, frontbuffer_height_scaled, frontbuffer_format);
  if (swap_texture_view == VK_NULL_HANDLE) {
    return;
  }

  {
    // XeniaDestiny: diagnostics (black-screen investigation), capped - the
    // front buffer and a sample of the gamma ramp at a few swaps.
    static uint32_t xdr_swaps = 0;
    ++xdr_swaps;
    if (xdr_swaps == 1 || xdr_swaps == 60 || xdr_swaps == 300 ||
        xdr_swaps == 900 || xdr_swaps == 1800) {
      const reg::DC_LUT_30_COLOR* t = gamma_ramp_256_entry_table();
      const reg::DC_LUT_PWL_DATA* p = gamma_ramp_pwl_rgb();
      XELOGI(
          "XDR: swap #{} fb {:08X} {}x{} fmt {} lut256 r[0,32,64,128,192,255]="
          "{} {} {} {} {} {} g255={} b255={} pwl[0,32,64,127].base={:04X} "
          "{:04X} {:04X} {:04X}",
          xdr_swaps, frontbuffer_ptr, frontbuffer_width, frontbuffer_height,
          uint32_t(frontbuffer_format), uint32_t(t[0].color_10_red),
          uint32_t(t[32].color_10_red), uint32_t(t[64].color_10_red),
          uint32_t(t[128].color_10_red), uint32_t(t[192].color_10_red),
          uint32_t(t[255].color_10_red), uint32_t(t[255].color_10_green),
          uint32_t(t[255].color_10_blue), uint32_t(p[0 * 3].base),
          uint32_t(p[32 * 3].base), uint32_t(p[64 * 3].base),
          uint32_t(p[127 * 3].base));
    }
  }

  presenter->RefreshGuestOutput(
      frontbuffer_width_scaled, frontbuffer_height_scaled, 1280, 720,
      [this, frontbuffer_width_scaled, frontbuffer_height_scaled,
       frontbuffer_format, swap_texture_view](
          ui::Presenter::GuestOutputRefreshContext& context) -> bool {
        // In case the swap command is the only one in the frame.
        if (!BeginSubmission(true)) {
          return false;
        }

        auto& vulkan_context = static_cast<
            ui::vulkan::VulkanPresenter::VulkanGuestOutputRefreshContext&>(
            context);
        uint64_t guest_output_image_version = vulkan_context.image_version();

        const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
        const ui::vulkan::VulkanDevice::Functions& dfn =
            vulkan_device->functions();
        const VkDevice device = vulkan_device->device();

        uint32_t swap_frame_index =
            uint32_t(frame_current_ % kMaxFramesInFlight);

        // This is according to D3D::InitializePresentationParameters from a
        // game executable, which initializes the 256-entry table gamma ramp for
        // 8_8_8_8 output and the PWL gamma ramp for 2_10_10_10.
        // TODO(Triang3l): Choose between the table and PWL based on
        // DC_LUTA_CONTROL, support both for all formats (and also different
        // increments for PWL).
        bool use_pwl_gamma_ramp =
            frontbuffer_format == xenos::TextureFormat::k_2_10_10_10 ||
            frontbuffer_format ==
                xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16;

        // TODO(Triang3l): FXAA can result in more than 8 bits of precision.
        context.SetIs8bpc(!use_pwl_gamma_ramp);

        // Update the gamma ramp if it's out of date.
        uint32_t& gamma_ramp_frame_index_ref =
            use_pwl_gamma_ramp ? gamma_ramp_pwl_current_frame_
                               : gamma_ramp_256_entry_table_current_frame_;
        if (gamma_ramp_frame_index_ref == UINT32_MAX) {
          constexpr uint32_t kGammaRampSize256EntryTable =
              sizeof(uint32_t) * 256;
          constexpr uint32_t kGammaRampSizePWL = sizeof(uint16_t) * 2 * 3 * 128;
          constexpr uint32_t kGammaRampSize =
              kGammaRampSize256EntryTable + kGammaRampSizePWL;
          uint32_t gamma_ramp_offset_in_frame =
              use_pwl_gamma_ramp ? kGammaRampSize256EntryTable : 0;
          uint32_t gamma_ramp_upload_offset =
              kGammaRampSize * swap_frame_index + gamma_ramp_offset_in_frame;
          uint32_t gamma_ramp_size = use_pwl_gamma_ramp
                                         ? kGammaRampSizePWL
                                         : kGammaRampSize256EntryTable;
          void* gamma_ramp_frame_upload =
              reinterpret_cast<uint8_t*>(gamma_ramp_upload_mapping_) +
              gamma_ramp_upload_offset;
          if (std::endian::native != std::endian::little &&
              use_pwl_gamma_ramp) {
            // R16G16 is first R16, where the shader expects the base, and
            // second G16, where the delta should be, but gamma_ramp_pwl_rgb()
            // is an array of 32-bit DC_LUT_PWL_DATA registers - swap 16 bits in
            // each 32.
            auto gamma_ramp_pwl_upload =
                reinterpret_cast<reg::DC_LUT_PWL_DATA*>(
                    gamma_ramp_frame_upload);
            const reg::DC_LUT_PWL_DATA* gamma_ramp_pwl = gamma_ramp_pwl_rgb();
            for (size_t i = 0; i < 128 * 3; ++i) {
              reg::DC_LUT_PWL_DATA& gamma_ramp_pwl_upload_entry =
                  gamma_ramp_pwl_upload[i];
              reg::DC_LUT_PWL_DATA gamma_ramp_pwl_entry = gamma_ramp_pwl[i];
              gamma_ramp_pwl_upload_entry.base = gamma_ramp_pwl_entry.delta;
              gamma_ramp_pwl_upload_entry.delta = gamma_ramp_pwl_entry.base;
            }
          } else {
            std::memcpy(
                gamma_ramp_frame_upload,
                use_pwl_gamma_ramp
                    ? static_cast<const void*>(gamma_ramp_pwl_rgb())
                    : static_cast<const void*>(gamma_ramp_256_entry_table()),
                gamma_ramp_size);
          }
          bool gamma_ramp_has_upload_buffer =
              gamma_ramp_upload_buffer_memory_ != VK_NULL_HANDLE;
          ui::vulkan::util::FlushMappedMemoryRange(
              vulkan_device,
              gamma_ramp_has_upload_buffer ? gamma_ramp_upload_buffer_memory_
                                           : gamma_ramp_buffer_memory_,
              gamma_ramp_upload_memory_type_, gamma_ramp_upload_offset,
              gamma_ramp_upload_memory_size_, gamma_ramp_size);
          if (gamma_ramp_has_upload_buffer) {
            // Copy from the host-visible buffer to the device-local one.
            PushBufferMemoryBarrier(
                gamma_ramp_buffer_, gamma_ramp_offset_in_frame, gamma_ramp_size,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_QUEUE_FAMILY_IGNORED,
                VK_QUEUE_FAMILY_IGNORED, false);
            SubmitBarriers(true);
            VkBufferCopy gamma_ramp_buffer_copy;
            gamma_ramp_buffer_copy.srcOffset = gamma_ramp_upload_offset;
            gamma_ramp_buffer_copy.dstOffset = gamma_ramp_offset_in_frame;
            gamma_ramp_buffer_copy.size = gamma_ramp_size;
            deferred_command_buffer_.CmdVkCopyBuffer(gamma_ramp_upload_buffer_,
                                                     gamma_ramp_buffer_, 1,
                                                     &gamma_ramp_buffer_copy);
            PushBufferMemoryBarrier(
                gamma_ramp_buffer_, gamma_ramp_offset_in_frame, gamma_ramp_size,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
          }
          // The device-local, but not host-visible, gamma ramp buffer doesn't
          // have per-frame sets of gamma ramps.
          gamma_ramp_frame_index_ref =
              gamma_ramp_has_upload_buffer ? 0 : swap_frame_index;
        }

        // Make sure a framebuffer is available for the current guest output
        // image version.
        size_t swap_framebuffer_index = SIZE_MAX;
        size_t swap_framebuffer_new_index = SIZE_MAX;
        // Try to find the existing framebuffer for the current guest output
        // image version, or an unused (without an existing framebuffer, or with
        // one, but that has never actually been used dynamically) slot.
        for (size_t i = 0; i < swap_framebuffers_.size(); ++i) {
          const SwapFramebuffer& existing_swap_framebuffer =
              swap_framebuffers_[i];
          if (existing_swap_framebuffer.framebuffer != VK_NULL_HANDLE &&
              existing_swap_framebuffer.version == guest_output_image_version) {
            swap_framebuffer_index = i;
            break;
          }
          if (existing_swap_framebuffer.framebuffer == VK_NULL_HANDLE ||
              !existing_swap_framebuffer.last_submission) {
            swap_framebuffer_new_index = i;
          }
        }
        if (swap_framebuffer_index == SIZE_MAX) {
          if (swap_framebuffer_new_index == SIZE_MAX) {
            // Replace the earliest used framebuffer.
            swap_framebuffer_new_index = 0;
            for (size_t i = 1; i < swap_framebuffers_.size(); ++i) {
              if (swap_framebuffers_[i].last_submission <
                  swap_framebuffers_[swap_framebuffer_new_index]
                      .last_submission) {
                swap_framebuffer_new_index = i;
              }
            }
          }
          swap_framebuffer_index = swap_framebuffer_new_index;
          SwapFramebuffer& new_swap_framebuffer =
              swap_framebuffers_[swap_framebuffer_new_index];
          if (new_swap_framebuffer.framebuffer != VK_NULL_HANDLE) {
            if (GetCompletedSubmission() >=
                new_swap_framebuffer.last_submission) {
              dfn.vkDestroyFramebuffer(device, new_swap_framebuffer.framebuffer,
                                       nullptr);
            } else {
              destroy_framebuffers_.emplace_back(
                  new_swap_framebuffer.last_submission,
                  new_swap_framebuffer.framebuffer);
            }
            new_swap_framebuffer.framebuffer = VK_NULL_HANDLE;
          }
          VkImageView guest_output_image_view = vulkan_context.image_view();
          VkFramebufferCreateInfo swap_framebuffer_create_info;
          swap_framebuffer_create_info.sType =
              VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
          swap_framebuffer_create_info.pNext = nullptr;
          swap_framebuffer_create_info.flags = 0;
          swap_framebuffer_create_info.renderPass =
              swap_apply_gamma_render_pass_;
          swap_framebuffer_create_info.attachmentCount = 1;
          swap_framebuffer_create_info.pAttachments = &guest_output_image_view;
          swap_framebuffer_create_info.width = frontbuffer_width_scaled;
          swap_framebuffer_create_info.height = frontbuffer_height_scaled;
          swap_framebuffer_create_info.layers = 1;
          if (dfn.vkCreateFramebuffer(
                  device, &swap_framebuffer_create_info, nullptr,
                  &new_swap_framebuffer.framebuffer) != VK_SUCCESS) {
            XELOGE("Failed to create the Vulkan framebuffer for presentation");
            return false;
          }
          new_swap_framebuffer.version = guest_output_image_version;
          // The actual submission index will be set if the framebuffer is
          // actually used, not dropped due to some error.
          new_swap_framebuffer.last_submission = 0;
        }

        if (vulkan_context.image_ever_written_previously()) {
          // Insert a barrier after the last presenter's usage of the guest
          // output image. Will be overwriting all the contents, so oldLayout
          // layout is UNDEFINED. The render pass will do the layout transition,
          // but newLayout must not be UNDEFINED.
          PushImageMemoryBarrier(
              vulkan_context.image(),
              ui::vulkan::util::InitializeSubresourceRange(),
              ui::vulkan::VulkanPresenter::kGuestOutputInternalStageMask,
              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
              ui::vulkan::VulkanPresenter::kGuestOutputInternalAccessMask,
              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
              VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }

        // End the current render pass before inserting barriers and starting a
        // new one, and insert the barrier.
        SubmitBarriers(true);

        SwapFramebuffer& swap_framebuffer =
            swap_framebuffers_[swap_framebuffer_index];
        swap_framebuffer.last_submission = GetCurrentSubmission();

        VkRenderPassBeginInfo render_pass_begin_info;
        render_pass_begin_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        render_pass_begin_info.pNext = nullptr;
        render_pass_begin_info.renderPass = swap_apply_gamma_render_pass_;
        render_pass_begin_info.framebuffer = swap_framebuffer.framebuffer;
        render_pass_begin_info.renderArea.offset.x = 0;
        render_pass_begin_info.renderArea.offset.y = 0;
        render_pass_begin_info.renderArea.extent.width =
            frontbuffer_width_scaled;
        render_pass_begin_info.renderArea.extent.height =
            frontbuffer_height_scaled;
        render_pass_begin_info.clearValueCount = 0;
        render_pass_begin_info.pClearValues = nullptr;
        deferred_command_buffer_.CmdVkBeginRenderPass(
            &render_pass_begin_info, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport viewport;
        viewport.x = 0.0f;
        viewport.y = 0.0f;
        viewport.width = float(frontbuffer_width_scaled);
        viewport.height = float(frontbuffer_height_scaled);
        viewport.minDepth = 0.0f;
        viewport.maxDepth = 1.0f;
        SetViewport(viewport);
        VkRect2D scissor;
        scissor.offset.x = 0;
        scissor.offset.y = 0;
        scissor.extent.width = frontbuffer_width_scaled;
        scissor.extent.height = frontbuffer_height_scaled;
        SetScissor(scissor);

        BindExternalGraphicsPipeline(
            use_pwl_gamma_ramp ? swap_apply_gamma_pwl_pipeline_
                               : swap_apply_gamma_256_entry_table_pipeline_);

        VkDescriptorSet swap_descriptor_source =
            swap_descriptors_source_[swap_frame_index];
        VkDescriptorImageInfo swap_descriptor_source_image_info;
        swap_descriptor_source_image_info.sampler = VK_NULL_HANDLE;
        swap_descriptor_source_image_info.imageView = swap_texture_view;
        swap_descriptor_source_image_info.imageLayout =
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet swap_descriptor_source_write;
        swap_descriptor_source_write.sType =
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        swap_descriptor_source_write.pNext = nullptr;
        swap_descriptor_source_write.dstSet = swap_descriptor_source;
        swap_descriptor_source_write.dstBinding = 0;
        swap_descriptor_source_write.dstArrayElement = 0;
        swap_descriptor_source_write.descriptorCount = 1;
        swap_descriptor_source_write.descriptorType =
            VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        swap_descriptor_source_write.pImageInfo =
            &swap_descriptor_source_image_info;
        swap_descriptor_source_write.pBufferInfo = nullptr;
        swap_descriptor_source_write.pTexelBufferView = nullptr;
        dfn.vkUpdateDescriptorSets(device, 1, &swap_descriptor_source_write, 0,
                                   nullptr);

        std::array<VkDescriptorSet, kSwapApplyGammaDescriptorSetCount>
            swap_descriptor_sets{};
        swap_descriptor_sets[kSwapApplyGammaDescriptorSetRamp] =
            swap_descriptors_gamma_ramp_[2 * gamma_ramp_frame_index_ref +
                                         uint32_t(use_pwl_gamma_ramp)];
        swap_descriptor_sets[kSwapApplyGammaDescriptorSetSource] =
            swap_descriptor_source;
        // TODO(Triang3l): Red / blue swap without imageViewFormatSwizzle.
        deferred_command_buffer_.CmdVkBindDescriptorSets(
            VK_PIPELINE_BIND_POINT_GRAPHICS, swap_apply_gamma_pipeline_layout_,
            0, uint32_t(swap_descriptor_sets.size()),
            swap_descriptor_sets.data(), 0, nullptr);

        deferred_command_buffer_.CmdVkDraw(3, 1, 0, 0);

        deferred_command_buffer_.CmdVkEndRenderPass();

        // Insert the release barrier.
        PushImageMemoryBarrier(
            vulkan_context.image(),
            ui::vulkan::util::InitializeSubresourceRange(),
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            ui::vulkan::VulkanPresenter::kGuestOutputInternalStageMask,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            ui::vulkan::VulkanPresenter::kGuestOutputInternalAccessMask,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            ui::vulkan::VulkanPresenter::kGuestOutputInternalLayout);

        // Need to submit all the commands before giving the image back to the
        // presenter so it can submit its own commands for displaying it to the
        // queue, and also need to submit the release barrier.
        EndSubmission(true);
        return true;
      });

  // End the frame even if did not present for any reason (the image refresher
  // was not called), to prevent leaking per-frame resources.
  EndSubmission(true);
}

bool VulkanCommandProcessor::PushBufferMemoryBarrier(
    VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size,
    VkPipelineStageFlags src_stage_mask, VkPipelineStageFlags dst_stage_mask,
    VkAccessFlags src_access_mask, VkAccessFlags dst_access_mask,
    uint32_t src_queue_family_index, uint32_t dst_queue_family_index,
    bool skip_if_equal) {
  if (skip_if_equal && src_stage_mask == dst_stage_mask &&
      src_access_mask == dst_access_mask &&
      src_queue_family_index == dst_queue_family_index) {
    return false;
  }

  // Separate different barriers for overlapping buffer ranges into different
  // pipeline barrier commands.
  for (const VkBufferMemoryBarrier& other_buffer_memory_barrier :
       pending_barriers_buffer_memory_barriers_) {
    if (other_buffer_memory_barrier.buffer != buffer ||
        (size != VK_WHOLE_SIZE &&
         offset + size <= other_buffer_memory_barrier.offset) ||
        (other_buffer_memory_barrier.size != VK_WHOLE_SIZE &&
         other_buffer_memory_barrier.offset +
                 other_buffer_memory_barrier.size <=
             offset)) {
      continue;
    }
    if (other_buffer_memory_barrier.offset == offset &&
        other_buffer_memory_barrier.size == size &&
        other_buffer_memory_barrier.srcAccessMask == src_access_mask &&
        other_buffer_memory_barrier.dstAccessMask == dst_access_mask &&
        other_buffer_memory_barrier.srcQueueFamilyIndex ==
            src_queue_family_index &&
        other_buffer_memory_barrier.dstQueueFamilyIndex ==
            dst_queue_family_index) {
      // The barrier is already pending.
      current_pending_barrier_.src_stage_mask |= src_stage_mask;
      current_pending_barrier_.dst_stage_mask |= dst_stage_mask;
      return true;
    }
    SplitPendingBarrier();
    break;
  }

  current_pending_barrier_.src_stage_mask |= src_stage_mask;
  current_pending_barrier_.dst_stage_mask |= dst_stage_mask;
  VkBufferMemoryBarrier& buffer_memory_barrier =
      pending_barriers_buffer_memory_barriers_.emplace_back();
  buffer_memory_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  buffer_memory_barrier.pNext = nullptr;
  buffer_memory_barrier.srcAccessMask = src_access_mask;
  buffer_memory_barrier.dstAccessMask = dst_access_mask;
  buffer_memory_barrier.srcQueueFamilyIndex = src_queue_family_index;
  buffer_memory_barrier.dstQueueFamilyIndex = dst_queue_family_index;
  buffer_memory_barrier.buffer = buffer;
  buffer_memory_barrier.offset = offset;
  buffer_memory_barrier.size = size;
  return true;
}

bool VulkanCommandProcessor::PushImageMemoryBarrier(
    VkImage image, const VkImageSubresourceRange& subresource_range,
    VkPipelineStageFlags src_stage_mask, VkPipelineStageFlags dst_stage_mask,
    VkAccessFlags src_access_mask, VkAccessFlags dst_access_mask,
    VkImageLayout old_layout, VkImageLayout new_layout,
    uint32_t src_queue_family_index, uint32_t dst_queue_family_index,
    bool skip_if_equal) {
  if (skip_if_equal && src_stage_mask == dst_stage_mask &&
      src_access_mask == dst_access_mask && old_layout == new_layout &&
      src_queue_family_index == dst_queue_family_index) {
    return false;
  }

  // Separate different barriers for overlapping image subresource ranges into
  // different pipeline barrier commands.
  for (const VkImageMemoryBarrier& other_image_memory_barrier :
       pending_barriers_image_memory_barriers_) {
    if (other_image_memory_barrier.image != image ||
        !(other_image_memory_barrier.subresourceRange.aspectMask &
          subresource_range.aspectMask) ||
        (subresource_range.levelCount != VK_REMAINING_MIP_LEVELS &&
         subresource_range.baseMipLevel + subresource_range.levelCount <=
             other_image_memory_barrier.subresourceRange.baseMipLevel) ||
        (other_image_memory_barrier.subresourceRange.levelCount !=
             VK_REMAINING_MIP_LEVELS &&
         other_image_memory_barrier.subresourceRange.baseMipLevel +
                 other_image_memory_barrier.subresourceRange.levelCount <=
             subresource_range.baseMipLevel) ||
        (subresource_range.layerCount != VK_REMAINING_ARRAY_LAYERS &&
         subresource_range.baseArrayLayer + subresource_range.layerCount <=
             other_image_memory_barrier.subresourceRange.baseArrayLayer) ||
        (other_image_memory_barrier.subresourceRange.layerCount !=
             VK_REMAINING_ARRAY_LAYERS &&
         other_image_memory_barrier.subresourceRange.baseArrayLayer +
                 other_image_memory_barrier.subresourceRange.layerCount <=
             subresource_range.baseArrayLayer)) {
      continue;
    }
    if (other_image_memory_barrier.subresourceRange.aspectMask ==
            subresource_range.aspectMask &&
        other_image_memory_barrier.subresourceRange.baseMipLevel ==
            subresource_range.baseMipLevel &&
        other_image_memory_barrier.subresourceRange.levelCount ==
            subresource_range.levelCount &&
        other_image_memory_barrier.subresourceRange.baseArrayLayer ==
            subresource_range.baseArrayLayer &&
        other_image_memory_barrier.subresourceRange.layerCount ==
            subresource_range.layerCount &&
        other_image_memory_barrier.srcAccessMask == src_access_mask &&
        other_image_memory_barrier.dstAccessMask == dst_access_mask &&
        other_image_memory_barrier.oldLayout == old_layout &&
        other_image_memory_barrier.newLayout == new_layout &&
        other_image_memory_barrier.srcQueueFamilyIndex ==
            src_queue_family_index &&
        other_image_memory_barrier.dstQueueFamilyIndex ==
            dst_queue_family_index) {
      // The barrier is already pending.
      current_pending_barrier_.src_stage_mask |= src_stage_mask;
      current_pending_barrier_.dst_stage_mask |= dst_stage_mask;
      return true;
    }
    SplitPendingBarrier();
    break;
  }

  current_pending_barrier_.src_stage_mask |= src_stage_mask;
  current_pending_barrier_.dst_stage_mask |= dst_stage_mask;
  VkImageMemoryBarrier& image_memory_barrier =
      pending_barriers_image_memory_barriers_.emplace_back();
  image_memory_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  image_memory_barrier.pNext = nullptr;
  image_memory_barrier.srcAccessMask = src_access_mask;
  image_memory_barrier.dstAccessMask = dst_access_mask;
  image_memory_barrier.oldLayout = old_layout;
  image_memory_barrier.newLayout = new_layout;
  image_memory_barrier.srcQueueFamilyIndex = src_queue_family_index;
  image_memory_barrier.dstQueueFamilyIndex = dst_queue_family_index;
  image_memory_barrier.image = image;
  image_memory_barrier.subresourceRange = subresource_range;
  return true;
}

bool VulkanCommandProcessor::SubmitBarriers(bool force_end_render_pass) {
  assert_true(submission_open_);
  SplitPendingBarrier();
  if (pending_barriers_.empty()) {
    if (force_end_render_pass) {
      EndRenderPass();
    }
    return false;
  }
  EndRenderPass();
  for (auto it = pending_barriers_.cbegin(); it != pending_barriers_.cend();
       ++it) {
    auto it_next = std::next(it);
    bool is_last = it_next == pending_barriers_.cend();
    // .data() + offset, not &[offset], for buffer and image barriers, because
    // if there are no buffer or image memory barriers in the last pipeline
    // barriers, the offsets may be equal to the sizes of the vectors.
    deferred_command_buffer_.CmdVkPipelineBarrier(
        it->src_stage_mask ? it->src_stage_mask
                           : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        it->dst_stage_mask ? it->dst_stage_mask
                           : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        0, 0, nullptr,
        uint32_t((is_last ? pending_barriers_buffer_memory_barriers_.size()
                          : it_next->buffer_memory_barriers_offset) -
                 it->buffer_memory_barriers_offset),
        pending_barriers_buffer_memory_barriers_.data() +
            it->buffer_memory_barriers_offset,
        uint32_t((is_last ? pending_barriers_image_memory_barriers_.size()
                          : it_next->image_memory_barriers_offset) -
                 it->image_memory_barriers_offset),
        pending_barriers_image_memory_barriers_.data() +
            it->image_memory_barriers_offset);
  }
  pending_barriers_.clear();
  pending_barriers_buffer_memory_barriers_.clear();
  pending_barriers_image_memory_barriers_.clear();
  current_pending_barrier_.buffer_memory_barriers_offset = 0;
  current_pending_barrier_.image_memory_barriers_offset = 0;
  return true;
}

void VulkanCommandProcessor::SubmitBarriersAndEnterRenderTargetCacheRenderPass(
    VkRenderPass render_pass,
    const VulkanRenderTargetCache::Framebuffer* framebuffer) {
  SubmitBarriers(false);
  if (current_render_pass_ == render_pass &&
      current_framebuffer_ == framebuffer) {
    return;
  }
  if (current_render_pass_ != VK_NULL_HANDLE) {
    deferred_command_buffer_.CmdVkEndRenderPass();
  }
  current_render_pass_ = render_pass;
  current_framebuffer_ = framebuffer;
  VkRenderPassBeginInfo render_pass_begin_info;
  render_pass_begin_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  render_pass_begin_info.pNext = nullptr;
  render_pass_begin_info.renderPass = render_pass;
  render_pass_begin_info.framebuffer = framebuffer->framebuffer;
  render_pass_begin_info.renderArea.offset.x = 0;
  render_pass_begin_info.renderArea.offset.y = 0;
  // TODO(Triang3l): Actual dirty width / height in the deferred command
  // buffer.
  render_pass_begin_info.renderArea.extent = framebuffer->host_extent;
  render_pass_begin_info.clearValueCount = 0;
  render_pass_begin_info.pClearValues = nullptr;
  deferred_command_buffer_.CmdVkBeginRenderPass(&render_pass_begin_info,
                                                VK_SUBPASS_CONTENTS_INLINE);
}

void VulkanCommandProcessor::EndRenderPass() {
  assert_true(submission_open_);
  if (current_render_pass_ == VK_NULL_HANDLE) {
    return;
  }
  deferred_command_buffer_.CmdVkEndRenderPass();
  current_render_pass_ = VK_NULL_HANDLE;
  current_framebuffer_ = nullptr;
}

VkDescriptorSet VulkanCommandProcessor::AllocateSingleTransientDescriptor(
    SingleTransientDescriptorLayout transient_descriptor_layout) {
  assert_true(frame_open_);
  VkDescriptorSet descriptor_set;
  std::vector<VkDescriptorSet>& transient_descriptors_free =
      single_transient_descriptors_free_[size_t(transient_descriptor_layout)];
  if (!transient_descriptors_free.empty()) {
    descriptor_set = transient_descriptors_free.back();
    transient_descriptors_free.pop_back();
  } else {
    const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
    const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
    const VkDevice device = vulkan_device->device();
    bool is_storage_buffer =
        transient_descriptor_layout ==
        SingleTransientDescriptorLayout::kStorageBufferCompute;
    ui::vulkan::LinkedTypeDescriptorSetAllocator&
        transient_descriptor_allocator =
            is_storage_buffer ? transient_descriptor_allocator_storage_buffer_
                              : transient_descriptor_allocator_uniform_buffer_;
    VkDescriptorPoolSize descriptor_count;
    descriptor_count.type = is_storage_buffer
                                ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    descriptor_count.descriptorCount = 1;
    descriptor_set = transient_descriptor_allocator.Allocate(
        GetSingleTransientDescriptorLayout(transient_descriptor_layout),
        &descriptor_count, 1);
    if (descriptor_set == VK_NULL_HANDLE) {
      return VK_NULL_HANDLE;
    }
  }
  UsedSingleTransientDescriptor used_descriptor;
  used_descriptor.frame = frame_current_;
  used_descriptor.layout = transient_descriptor_layout;
  used_descriptor.set = descriptor_set;
  single_transient_descriptors_used_.emplace_back(used_descriptor);
  return descriptor_set;
}

VkDescriptorSetLayout VulkanCommandProcessor::GetTextureDescriptorSetLayout(
    bool is_vertex, size_t texture_count, size_t sampler_count) {
  size_t binding_count = texture_count + sampler_count;
  if (!binding_count) {
    return descriptor_set_layout_empty_;
  }

  TextureDescriptorSetLayoutKey texture_descriptor_set_layout_key;
  texture_descriptor_set_layout_key.texture_count = uint32_t(texture_count);
  texture_descriptor_set_layout_key.sampler_count = uint32_t(sampler_count);
  texture_descriptor_set_layout_key.is_vertex = uint32_t(is_vertex);
  auto it_existing =
      descriptor_set_layouts_textures_.find(texture_descriptor_set_layout_key);
  if (it_existing != descriptor_set_layouts_textures_.end()) {
    return it_existing->second;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  descriptor_set_layout_bindings_.clear();
  descriptor_set_layout_bindings_.reserve(binding_count);
  VkShaderStageFlags stage_flags =
      is_vertex ? guest_shader_vertex_stages_ : VK_SHADER_STAGE_FRAGMENT_BIT;
  for (size_t i = 0; i < texture_count; ++i) {
    VkDescriptorSetLayoutBinding& descriptor_set_layout_binding =
        descriptor_set_layout_bindings_.emplace_back();
    descriptor_set_layout_binding.binding = uint32_t(i);
    descriptor_set_layout_binding.descriptorType =
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    descriptor_set_layout_binding.descriptorCount = 1;
    descriptor_set_layout_binding.stageFlags = stage_flags;
  }
  for (size_t i = 0; i < sampler_count; ++i) {
    VkDescriptorSetLayoutBinding& descriptor_set_layout_binding =
        descriptor_set_layout_bindings_.emplace_back();
    descriptor_set_layout_binding.binding = uint32_t(texture_count + i);
    descriptor_set_layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    descriptor_set_layout_binding.descriptorCount = 1;
    descriptor_set_layout_binding.stageFlags = stage_flags;
  }
  VkDescriptorSetLayoutCreateInfo descriptor_set_layout_create_info;
  descriptor_set_layout_create_info.sType =
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  descriptor_set_layout_create_info.pNext = nullptr;
  descriptor_set_layout_create_info.flags = 0;
  descriptor_set_layout_create_info.bindingCount = uint32_t(binding_count);
  descriptor_set_layout_create_info.pBindings =
      descriptor_set_layout_bindings_.data();
  VkDescriptorSetLayout texture_descriptor_set_layout;
  if (dfn.vkCreateDescriptorSetLayout(
          device, &descriptor_set_layout_create_info, nullptr,
          &texture_descriptor_set_layout) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  descriptor_set_layouts_textures_.emplace(texture_descriptor_set_layout_key,
                                           texture_descriptor_set_layout);
  return texture_descriptor_set_layout;
}

const VulkanPipelineCache::PipelineLayoutProvider*
VulkanCommandProcessor::GetPipelineLayout(size_t texture_count_pixel,
                                          size_t sampler_count_pixel,
                                          size_t texture_count_vertex,
                                          size_t sampler_count_vertex) {
  PipelineLayoutKey pipeline_layout_key;
  pipeline_layout_key.texture_count_pixel = uint16_t(texture_count_pixel);
  pipeline_layout_key.sampler_count_pixel = uint16_t(sampler_count_pixel);
  pipeline_layout_key.texture_count_vertex = uint16_t(texture_count_vertex);
  pipeline_layout_key.sampler_count_vertex = uint16_t(sampler_count_vertex);
  {
    auto it = pipeline_layouts_.find(pipeline_layout_key);
    if (it != pipeline_layouts_.end()) {
      return &it->second;
    }
  }

  VkDescriptorSetLayout descriptor_set_layout_textures_vertex =
      GetTextureDescriptorSetLayout(true, texture_count_vertex,
                                    sampler_count_vertex);
  if (descriptor_set_layout_textures_vertex == VK_NULL_HANDLE) {
    XELOGE(
        "Failed to obtain a Vulkan descriptor set layout for {} sampled images "
        "and {} samplers for guest vertex shaders",
        texture_count_vertex, sampler_count_vertex);
    return nullptr;
  }
  VkDescriptorSetLayout descriptor_set_layout_textures_pixel =
      GetTextureDescriptorSetLayout(false, texture_count_pixel,
                                    sampler_count_pixel);
  if (descriptor_set_layout_textures_pixel == VK_NULL_HANDLE) {
    XELOGE(
        "Failed to obtain a Vulkan descriptor set layout for {} sampled images "
        "and {} samplers for guest pixel shaders",
        texture_count_pixel, sampler_count_pixel);
    return nullptr;
  }

  VkDescriptorSetLayout
      descriptor_set_layouts[SpirvShaderTranslator::kDescriptorSetCount];
  // Immutable layouts.
  descriptor_set_layouts
      [SpirvShaderTranslator::kDescriptorSetSharedMemoryAndEdram] =
          descriptor_set_layout_shared_memory_and_edram_;
  descriptor_set_layouts[SpirvShaderTranslator::kDescriptorSetConstants] =
      descriptor_set_layout_constants_;
  // Mutable layouts.
  descriptor_set_layouts[SpirvShaderTranslator::kDescriptorSetTexturesVertex] =
      descriptor_set_layout_textures_vertex;
  descriptor_set_layouts[SpirvShaderTranslator::kDescriptorSetTexturesPixel] =
      descriptor_set_layout_textures_pixel;

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  VkPipelineLayoutCreateInfo pipeline_layout_create_info;
  pipeline_layout_create_info.sType =
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  pipeline_layout_create_info.pNext = nullptr;
  pipeline_layout_create_info.flags = 0;
  pipeline_layout_create_info.setLayoutCount =
      uint32_t(xe::countof(descriptor_set_layouts));
  pipeline_layout_create_info.pSetLayouts = descriptor_set_layouts;
  pipeline_layout_create_info.pushConstantRangeCount = 0;
  pipeline_layout_create_info.pPushConstantRanges = nullptr;
  VkPipelineLayout pipeline_layout;
  if (dfn.vkCreatePipelineLayout(device, &pipeline_layout_create_info, nullptr,
                                 &pipeline_layout) != VK_SUCCESS) {
    XELOGE(
        "Failed to create a Vulkan pipeline layout for guest drawing with {} "
        "pixel shader and {} vertex shader textures",
        texture_count_pixel, texture_count_vertex);
    return nullptr;
  }
  auto emplaced_pair = pipeline_layouts_.emplace(
      std::piecewise_construct, std::forward_as_tuple(pipeline_layout_key),
      std::forward_as_tuple(pipeline_layout,
                            descriptor_set_layout_textures_vertex,
                            descriptor_set_layout_textures_pixel));
  // unordered_map insertion doesn't invalidate element references.
  return &emplaced_pair.first->second;
}

VulkanCommandProcessor::ScratchBufferAcquisition
VulkanCommandProcessor::AcquireScratchGpuBuffer(
    VkDeviceSize size, VkPipelineStageFlags initial_stage_mask,
    VkAccessFlags initial_access_mask) {
  assert_true(submission_open_);
  assert_false(scratch_buffer_used_);
  if (!submission_open_ || scratch_buffer_used_ || !size) {
    return ScratchBufferAcquisition();
  }

  uint64_t submission_current = GetCurrentSubmission();

  if (scratch_buffer_ != VK_NULL_HANDLE && size <= scratch_buffer_size_) {
    // Already used previously - transition.
    PushBufferMemoryBarrier(scratch_buffer_, 0, VK_WHOLE_SIZE,
                            scratch_buffer_last_stage_mask_, initial_stage_mask,
                            scratch_buffer_last_access_mask_,
                            initial_access_mask);
    scratch_buffer_last_stage_mask_ = initial_stage_mask;
    scratch_buffer_last_access_mask_ = initial_access_mask;
    scratch_buffer_last_usage_submission_ = submission_current;
    scratch_buffer_used_ = true;
    return ScratchBufferAcquisition(*this, scratch_buffer_, initial_stage_mask,
                                    initial_access_mask);
  }

  size = xe::align(size, kScratchBufferSizeIncrement);

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();

  VkDeviceMemory new_scratch_buffer_memory;
  VkBuffer new_scratch_buffer;
  // VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT for
  // texture loading.
  if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
          vulkan_device, size,
          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
          ui::vulkan::util::MemoryPurpose::kDeviceLocal, new_scratch_buffer,
          new_scratch_buffer_memory)) {
    XELOGE(
        "VulkanCommandProcessor: Failed to create a {} MB scratch GPU buffer",
        size >> 20);
    return ScratchBufferAcquisition();
  }

  if (GetCompletedSubmission() >= scratch_buffer_last_usage_submission_) {
    const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
    const VkDevice device = vulkan_device->device();
    if (scratch_buffer_ != VK_NULL_HANDLE) {
      dfn.vkDestroyBuffer(device, scratch_buffer_, nullptr);
    }
    if (scratch_buffer_memory_ != VK_NULL_HANDLE) {
      dfn.vkFreeMemory(device, scratch_buffer_memory_, nullptr);
    }
  } else {
    if (scratch_buffer_ != VK_NULL_HANDLE) {
      destroy_buffers_.emplace_back(scratch_buffer_last_usage_submission_,
                                    scratch_buffer_);
    }
    if (scratch_buffer_memory_ != VK_NULL_HANDLE) {
      destroy_memory_.emplace_back(scratch_buffer_last_usage_submission_,
                                   scratch_buffer_memory_);
    }
  }

  scratch_buffer_memory_ = new_scratch_buffer_memory;
  scratch_buffer_ = new_scratch_buffer;
  scratch_buffer_size_ = size;
  // Not used yet, no need for a barrier.
  scratch_buffer_last_stage_mask_ = initial_access_mask;
  scratch_buffer_last_access_mask_ = initial_stage_mask;
  scratch_buffer_last_usage_submission_ = submission_current;
  scratch_buffer_used_ = true;
  return ScratchBufferAcquisition(*this, new_scratch_buffer, initial_stage_mask,
                                  initial_access_mask);
}

void VulkanCommandProcessor::BindExternalGraphicsPipeline(
    VkPipeline pipeline, bool keep_dynamic_depth_bias,
    bool keep_dynamic_blend_constants, bool keep_dynamic_stencil_mask_ref) {
  if (!keep_dynamic_depth_bias) {
    dynamic_depth_bias_update_needed_ = true;
  }
  if (!keep_dynamic_blend_constants) {
    dynamic_blend_constants_update_needed_ = true;
  }
  if (!keep_dynamic_stencil_mask_ref) {
    dynamic_stencil_compare_mask_front_update_needed_ = true;
    dynamic_stencil_compare_mask_back_update_needed_ = true;
    dynamic_stencil_write_mask_front_update_needed_ = true;
    dynamic_stencil_write_mask_back_update_needed_ = true;
    dynamic_stencil_reference_front_update_needed_ = true;
    dynamic_stencil_reference_back_update_needed_ = true;
  }
  if (current_external_graphics_pipeline_ == pipeline) {
    return;
  }
  deferred_command_buffer_.CmdVkBindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS,
                                             pipeline);
  current_external_graphics_pipeline_ = pipeline;
  current_guest_graphics_pipeline_ = nullptr;
  current_guest_graphics_pipeline_layout_ = VK_NULL_HANDLE;
}

void VulkanCommandProcessor::BindExternalComputePipeline(VkPipeline pipeline) {
  if (current_external_compute_pipeline_ == pipeline) {
    return;
  }
  deferred_command_buffer_.CmdVkBindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE,
                                             pipeline);
  current_external_compute_pipeline_ = pipeline;
}

void VulkanCommandProcessor::SetViewport(const VkViewport& viewport) {
  if (!dynamic_viewport_update_needed_) {
    dynamic_viewport_update_needed_ |= dynamic_viewport_.x != viewport.x;
    dynamic_viewport_update_needed_ |= dynamic_viewport_.y != viewport.y;
    dynamic_viewport_update_needed_ |=
        dynamic_viewport_.width != viewport.width;
    dynamic_viewport_update_needed_ |=
        dynamic_viewport_.height != viewport.height;
    dynamic_viewport_update_needed_ |=
        dynamic_viewport_.minDepth != viewport.minDepth;
    dynamic_viewport_update_needed_ |=
        dynamic_viewport_.maxDepth != viewport.maxDepth;
  }
  if (dynamic_viewport_update_needed_) {
    dynamic_viewport_ = viewport;
    deferred_command_buffer_.CmdVkSetViewport(0, 1, &dynamic_viewport_);
    dynamic_viewport_update_needed_ = false;
  }
}

void VulkanCommandProcessor::SetScissor(const VkRect2D& scissor) {
  if (!dynamic_scissor_update_needed_) {
    dynamic_scissor_update_needed_ |=
        dynamic_scissor_.offset.x != scissor.offset.x;
    dynamic_scissor_update_needed_ |=
        dynamic_scissor_.offset.y != scissor.offset.y;
    dynamic_scissor_update_needed_ |=
        dynamic_scissor_.extent.width != scissor.extent.width;
    dynamic_scissor_update_needed_ |=
        dynamic_scissor_.extent.height != scissor.extent.height;
  }
  if (dynamic_scissor_update_needed_) {
    dynamic_scissor_ = scissor;
    deferred_command_buffer_.CmdVkSetScissor(0, 1, &dynamic_scissor_);
    dynamic_scissor_update_needed_ = false;
  }
}

Shader* VulkanCommandProcessor::LoadShader(xenos::ShaderType shader_type,
                                           uint32_t guest_address,
                                           const uint32_t* host_address,
                                           uint32_t dword_count) {
  return pipeline_cache_->LoadShader(shader_type, host_address, dword_count,
                                     guest_address);  // XeniaDestiny: sightings
}

bool VulkanCommandProcessor::IssueDraw(xenos::PrimitiveType prim_type,
                                       uint32_t index_count,
                                       IndexBufferInfo* index_buffer_info,
                                       bool major_mode_explicit) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  ++XdrFrame().draws;  // XeniaDestiny (AU2): per-frame draw count (read only by the XDR_AUDIO_DIAG probe)
  // XeniaDestiny (DP-2): everything recorded so far is complete.
  deferred_command_buffer_.XdrStreamPublish();

  const RegisterFile& regs = *register_file_;

  xenos::EdramMode edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode == xenos::EdramMode::kCopy) {
    // Special copy handling.
    return IssueCopy();
  }

  const ui::vulkan::VulkanDevice::Properties& device_properties =
      GetVulkanDevice()->properties();

  memexport_ranges_.clear();

  // Vertex shader analysis.
  auto vertex_shader = static_cast<VulkanShader*>(active_vertex_shader());
  if (!vertex_shader) {
    // Always need a vertex shader.
    return false;
  }
  {
    // XeniaDestiny: draw bisection (xdr_gpu.ctl skipa / skipb / skipps).
    XdrGpuState& xg = XdrGpu();
    uint32_t xi = xg.draw_index++;
    bool xdr_skip =
        (xg.skip_to && xi >= xg.skip_from && xi < xg.skip_to) ||
        (xg.skip_ps && active_pixel_shader() &&
         (active_pixel_shader()->ucode_data_hash() & 0xFFFFFFFF) == xg.skip_ps);  // low 32 bits
    // XeniaDestiny: GFX-V drawmap=<frames> (ctl key): one line per draw of the
    // next frame(s), capped at 2000 lines per set: the draw index, its vertex
    // and pixel shader hashes and whether the bisection skips it.
    if (xg.draw_map_frames && xg.draw_map_lines < 2000) {
      ++xg.draw_map_lines;
      XELOGI("XDR: drawmap frame {} i {} vs {:016X} ps {:016X} prim {} n {} skip {}",
             xg.frame, xi, vertex_shader->ucode_data_hash(),
             active_pixel_shader() ? active_pixel_shader()->ucode_data_hash() : 0,
             uint32_t(prim_type), index_count, xdr_skip ? 1 : 0);
    }
    // XeniaDestiny: ctl psconst - the pixel shader's float / fetch constants.
    if (xg.ps_const_draws && active_pixel_shader() &&
        (active_pixel_shader()->ucode_data_hash() & 0xFFFFFFFF) == xg.ps_const) {
      --xg.ps_const_draws;
      xg.ps_const_sd = true;
      const RegisterFile& pc_regs = *register_file_;
      auto pc_line = [&](uint32_t first, uint32_t count) {
        std::string line;
        for (uint32_t c = first; c < first + count; ++c) {
          const float* v = reinterpret_cast<const float*>(
              &pc_regs.values[XE_GPU_REG_SHADER_CONSTANT_256_X + c * 4]);
          line += fmt::format(" c{}=({:g},{:g},{:g},{:g})", c, v[0], v[1], v[2],
                              v[3]);
        }
        XELOGI("XDR: psconst frame {} ps {:016X}{}", xg.frame,
               active_pixel_shader()->ucode_data_hash(), line);
      };
      for (uint32_t c = 0; c < 32; c += 8) {
        pc_line(c, 8);
      }
      for (uint32_t c = 240; c < 256; c += 8) {
        pc_line(c, 8);
      }
      for (uint32_t t = 0; t < 8; ++t) {
        const uint32_t* f =
            &pc_regs.values[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + t * 6];
        XELOGI("XDR: psconst fetch {} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
               t, f[0], f[1], f[2], f[3], f[4], f[5]);
      }
    }
    if (xdr_skip) {
      return true;
    }
  }
  pipeline_cache_->AnalyzeShaderUcode(*vertex_shader);
  if (XdrGpu().vs_diag && vertex_shader->ucode_data_hash() == XdrGpu().vs_diag) {
    // XeniaDestiny: GFX-V vsdiag (ctl vsdiag=<hash>; off = one compare).
    XdrVsDiag(regs, *memory_, *vertex_shader, active_pixel_shader(),
              XdrGpu().draw_index - 1, XdrGpu().frame, index_count, prim_type);
  }
  {
    // XeniaDestiny: diagnostics - log one burst of draw state ~25 s after the
    // first draw (black-screen investigation), capped.
    // XDR_DRAWDIAG_AT=<seconds after the first draw> moves the window.
    static auto xdr_first = std::chrono::steady_clock::now();
    static const int xdr_at_ms = [] {
      const char* e = std::getenv("XDR_DRAWDIAG_AT");
      return e ? int(std::atof(e) * 1000.0) : 25000;
    }();
    static uint32_t xdr_n = 0;
    if (xdr_n < 400 && std::chrono::steady_clock::now() - xdr_first >
                           std::chrono::milliseconds(xdr_at_ms)) {
      ++xdr_n;
      auto* ps = active_pixel_shader();
      XELOGI(
          "XDR: draw prim {} n {} mode {} vs {:016X} ps {:016X} surf {:08X} "
          "cinfo0 {:08X} cmask {:08X} blend0 {:08X} cctl {:08X} depth {:08X} "
          "vte {:08X} vp {:08X} {:08X} {:08X} {:08X} scBR {:08X} "
          "psc8 {:08X} {:08X} {:08X} {:08X} psc12 {:08X} {:08X} {:08X} {:08X}",
          uint32_t(prim_type), index_count, uint32_t(edram_mode),
          vertex_shader->ucode_data_hash(), ps ? ps->ucode_data_hash() : 0,
          regs[XE_GPU_REG_RB_SURFACE_INFO], regs[XE_GPU_REG_RB_COLOR_INFO],
          regs[XE_GPU_REG_RB_COLOR_MASK], regs[XE_GPU_REG_RB_BLENDCONTROL0],
          regs[XE_GPU_REG_RB_COLORCONTROL], regs[XE_GPU_REG_RB_DEPTHCONTROL],
          regs[XE_GPU_REG_PA_CL_VTE_CNTL], regs[XE_GPU_REG_PA_CL_VPORT_XSCALE],
          regs[XE_GPU_REG_PA_CL_VPORT_XOFFSET],
          regs[XE_GPU_REG_PA_CL_VPORT_YSCALE],
          regs[XE_GPU_REG_PA_CL_VPORT_YOFFSET],
          regs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR],
          regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 32],
          regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 33],
          regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 34],
          regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 35],
          regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 48],
          regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 49],
          regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 50],
          regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 51]);
      // XeniaDestiny: UI quad detail - VS constants, vertex fetch, vertices,
      // first PS texture fetch constant.
      static uint32_t xdr_ui = 0;
      if (vertex_shader->ucode_data_hash() == 0x0E4A41FCB4A4197Full &&
          xdr_ui < 40) {
        ++xdr_ui;
        auto vc = [&](uint32_t c, uint32_t k) {
          return xe::memory::Reinterpret<float>(
              regs[XE_GPU_REG_SHADER_CONSTANT_000_X + c * 4 + k]);
        };
        std::string s;
        for (uint32_t c : {1u, 2u, 3u, 4u, 8u, 9u, 10u, 11u}) {
          s += fmt::format(" c{}=({:g},{:g},{:g},{:g})", c, vc(c, 0), vc(c, 1),
                           vc(c, 2), vc(c, 3));
        }
        for (const Shader::VertexBinding& vb :
             vertex_shader->vertex_bindings()) {
          auto vf = regs.GetVertexFetch(vb.fetch_constant);
          s += fmt::format(" vf{} {:08X} {:08X} v=", vb.fetch_constant,
                           vf.dword_0, vf.dword_1);
          const uint32_t* vp = reinterpret_cast<const uint32_t*>(
              memory_->TranslatePhysical(vf.address << 2));
          for (uint32_t i = 0; i < 16 && i < (vf.size); ++i) {
            uint32_t d = xenos::GpuSwap(vp[i], vf.endian);
            s += fmt::format("{:g},", xe::memory::Reinterpret<float>(d));
          }
          break;
        }
        if (ps) {
          for (const auto& tb : ps->texture_bindings()) {
            uint32_t base = XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 +
                            tb.fetch_constant * 6;
            s += fmt::format(" tf{} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
                             tb.fetch_constant, regs[base], regs[base + 1],
                             regs[base + 2], regs[base + 3], regs[base + 4],
                             regs[base + 5]);
            break;
          }
        }
        XELOGI("XDR: uiquad sc {:08X} clip {:08X} vtx {:08X}{}",
               regs[XE_GPU_REG_PA_SU_SC_MODE_CNTL],
               regs[XE_GPU_REG_PA_CL_CLIP_CNTL],
               regs[XE_GPU_REG_PA_SU_VTX_CNTL], s);
      }
    }
  }
  // TODO(Triang3l): If the shader uses memory export, but
  // vertexPipelineStoresAndAtomics is not supported, convert the vertex shader
  // to a compute shader and dispatch it after the draw if the draw doesn't use
  // tessellation.
  if (vertex_shader->memexport_eM_written() != 0 &&
      device_properties.vertexPipelineStoresAndAtomics) {
    draw_util::AddMemExportRanges(regs, *vertex_shader, memexport_ranges_);
  }

  // Pixel shader analysis.
  bool primitive_polygonal = draw_util::IsPrimitivePolygonal(regs);
  bool is_rasterization_done =
      draw_util::IsRasterizationPotentiallyDone(regs, primitive_polygonal);
  VulkanShader* pixel_shader = nullptr;
  if (is_rasterization_done) {
    // See xenos::EdramMode for explanation why the pixel shader is only used
    // when it's kColorDepth here.
    if (edram_mode == xenos::EdramMode::kColorDepth) {
      pixel_shader = static_cast<VulkanShader*>(active_pixel_shader());
      if (pixel_shader) {
        pipeline_cache_->AnalyzeShaderUcode(*pixel_shader);
        if (!draw_util::IsPixelShaderNeededWithRasterization(*pixel_shader,
                                                             regs)) {
          pixel_shader = nullptr;
        }
      }
    }
  } else {
    // Disabling pixel shader for this case is also required by the pipeline
    // cache.
    if (memexport_ranges_.empty()) {
      // This draw has no effect.
      return true;
    }
  }
  if (vertex_shader->writes_point_size_edge_flag_kill_vertex() & 0b100) {
    // XeniaDestiny: log the first draw of each vertex shader that writes the
    // vertex kill flag (capped at 48 shaders; XdrGpuState::vtx_kill).
    static std::vector<uint64_t> xdr_kill_vs;
    uint64_t h = vertex_shader->ucode_data_hash();
    if (xdr_kill_vs.size() < 48 &&
        std::find(xdr_kill_vs.begin(), xdr_kill_vs.end(), h) ==
            xdr_kill_vs.end()) {
      xdr_kill_vs.push_back(h);
      XELOGI(
          "XDR: vs writes vertex kill {:016X} ps {:016X} frame {} clip_cntl "
          "{:08X} prim {} n {} surf {:08X} kill {}",
          h,
          active_pixel_shader() ? active_pixel_shader()->ucode_data_hash() : 0,
          XdrGpu().frame, regs[XE_GPU_REG_PA_CL_CLIP_CNTL],
          uint32_t(prim_type), index_count, regs[XE_GPU_REG_RB_SURFACE_INFO],
          XdrGpu().vtx_kill);
    }
  }
  if (regs.Get<reg::PA_CL_CLIP_CNTL>().ucp_ena &&
      !regs.Get<reg::PA_CL_CLIP_CNTL>().clip_disable) {
    // XeniaDestiny: user clip planes are not implemented in the SPIR-V vertex
    // shader (the DXBC one writes SV_ClipDistance / SV_CullDistance); log the
    // first draw of each vertex shader that has them enabled (capped at 32).
    static std::vector<uint64_t> xdr_ucp_vs;
    uint64_t h = vertex_shader->ucode_data_hash();
    if (xdr_ucp_vs.size() < 32 &&
        std::find(xdr_ucp_vs.begin(), xdr_ucp_vs.end(), h) ==
            xdr_ucp_vs.end()) {
      xdr_ucp_vs.push_back(h);
      XELOGI(
          "XDR: vs with user clip planes {:016X} ps {:016X} frame {} "
          "clip_cntl {:08X} prim {} n {} surf {:08X}",
          h,
          active_pixel_shader() ? active_pixel_shader()->ucode_data_hash() : 0,
          XdrGpu().frame, regs[XE_GPU_REG_PA_CL_CLIP_CNTL],
          uint32_t(prim_type), index_count, regs[XE_GPU_REG_RB_SURFACE_INFO]);
    }
  }
  if (pixel_shader && pixel_shader->writes_depth()) {
    // XeniaDestiny: log the first draw of each pixel shader that writes oDepth
    // (capped at 48 shaders; XDR_PS_DEPTH decides whether it reaches the host).
    static std::vector<uint64_t> xdr_depth_ps;
    uint64_t h = pixel_shader->ucode_data_hash();
    if (xdr_depth_ps.size() < 48 &&
        std::find(xdr_depth_ps.begin(), xdr_depth_ps.end(), h) ==
            xdr_depth_ps.end()) {
      xdr_depth_ps.push_back(h);
      XELOGI(
          "XDR: ps writes depth {:016X} vs {:016X} frame {} surf {:08X} di "
          "{:08X} dctl {:08X} cmask {:08X} export {}",
          h, vertex_shader->ucode_data_hash(), XdrGpu().frame,
          regs[XE_GPU_REG_RB_SURFACE_INFO], regs[XE_GPU_REG_RB_DEPTH_INFO],
          regs[XE_GPU_REG_RB_DEPTHCONTROL], regs[XE_GPU_REG_RB_COLOR_MASK],
          XdrGpu().ps_depth);
    }
  }
  if (pixel_shader && pixel_shader->memexport_eM_written() != 0 &&
      device_properties.fragmentStoresAndAtomics) {
    draw_util::AddMemExportRanges(regs, *pixel_shader, memexport_ranges_);
  }

  uint32_t ps_param_gen_pos = UINT32_MAX;
  uint32_t interpolator_mask =
      pixel_shader ? (vertex_shader->writes_interpolators() &
                      pixel_shader->GetInterpolatorInputMask(
                          regs.Get<reg::SQ_PROGRAM_CNTL>(),
                          regs.Get<reg::SQ_CONTEXT_MISC>(), ps_param_gen_pos))
                   : 0;

  PrimitiveProcessor::ProcessingResult primitive_processing_result;
  SpirvShaderTranslator::Modification vertex_shader_modification;
  SpirvShaderTranslator::Modification pixel_shader_modification;
  VulkanShader::VulkanTranslation* vertex_shader_translation;
  VulkanShader::VulkanTranslation* pixel_shader_translation;

  // Two iterations because a submission (even the current one - in which case
  // it needs to be ended, and a new one must be started) may need to be awaited
  // in case of a sampler count overflow, and if that happens, all subsystem
  // updates done previously must be performed again because the updates done
  // before the awaiting may be referencing objects destroyed by
  // CompletedSubmissionUpdated.
  for (uint32_t i = 0; i < 2; ++i) {
    if (!BeginSubmission(true)) {
      return false;
    }

    // Process primitives.
    if (!primitive_processor_->Process(primitive_processing_result)) {
      return false;
    }
    if (!primitive_processing_result.host_draw_vertex_count) {
      // Nothing to draw.
      return true;
    }
    // TODO(Triang3l): Tessellation, geometry-type-specific vertex shader,
    // vertex shader as compute.
    if (primitive_processing_result.host_vertex_shader_type !=
            Shader::HostVertexShaderType::kVertex &&
        primitive_processing_result.host_vertex_shader_type !=
            Shader::HostVertexShaderType::kPointListAsTriangleStrip) {
      return false;
    }

    // Shader modifications.
    vertex_shader_modification =
        pipeline_cache_->GetCurrentVertexShaderModification(
            *vertex_shader, primitive_processing_result.host_vertex_shader_type,
            interpolator_mask, ps_param_gen_pos != UINT32_MAX);
    pixel_shader_modification =
        pixel_shader ? pipeline_cache_->GetCurrentPixelShaderModification(
                           *pixel_shader, interpolator_mask, ps_param_gen_pos)
                     : SpirvShaderTranslator::Modification(0);

    // Translate the shaders now to obtain the sampler bindings.
    vertex_shader_translation = static_cast<VulkanShader::VulkanTranslation*>(
        vertex_shader->GetOrCreateTranslation(
            vertex_shader_modification.value));
    pixel_shader_translation =
        pixel_shader ? static_cast<VulkanShader::VulkanTranslation*>(
                           pixel_shader->GetOrCreateTranslation(
                               pixel_shader_modification.value))
                     : nullptr;
    // XeniaDestiny (vulkan_async_shaders): a draw whose shader is still being
    // translated on a creation thread is skipped this time (nothing drawn);
    // draws that write guest memory (memexport) never are.
    {
      bool xdr_writes_memory =
          vertex_shader->memexport_eM_written() != 0 ||
          (pixel_shader && pixel_shader->memexport_eM_written() != 0);
      auto xdr_state = pipeline_cache_->EnsureShadersTranslatedAsync(
          vertex_shader_translation, pixel_shader_translation,
          xdr_writes_memory);
      if (xdr_state ==
          VulkanPipelineCache::XdrTranslationState::kFailed) {
        return false;
      }
      if (xdr_state ==
          VulkanPipelineCache::XdrTranslationState::kPending) {
        return true;
      }
    }

    // Obtain the samplers. Note that the bindings don't depend on the shader
    // modification, so if on the second iteration of this loop it becomes
    // different for some reason (like a race condition with the guest in index
    // buffer processing in the primitive processor resulting in different host
    // vertex shader types), the bindings will stay the same.
    // TODO(Triang3l): Sampler caching and reuse for adjacent draws within one
    // submission.
    uint32_t samplers_overflowed_count = 0;
    for (uint32_t j = 0; j < 2; ++j) {
      std::vector<std::pair<VulkanTextureCache::SamplerParameters, VkSampler>>&
          shader_samplers =
              j ? current_samplers_pixel_ : current_samplers_vertex_;
      if (!i) {
        shader_samplers.clear();
      }
      const VulkanShader* shader = j ? pixel_shader : vertex_shader;
      if (!shader) {
        continue;
      }
      const std::vector<VulkanShader::SamplerBinding>& shader_sampler_bindings =
          shader->GetSamplerBindingsAfterTranslation();
      if (!i) {
        shader_samplers.reserve(shader_sampler_bindings.size());
        for (const VulkanShader::SamplerBinding& shader_sampler_binding :
             shader_sampler_bindings) {
          shader_samplers.emplace_back(
              texture_cache_->GetSamplerParameters(shader_sampler_binding),
              VK_NULL_HANDLE);
        }
      }
      for (std::pair<VulkanTextureCache::SamplerParameters, VkSampler>&
               shader_sampler_pair : shader_samplers) {
        // UseSampler calls are needed even on the second iteration in case the
        // submission was broken (and thus the last usage submission indices for
        // the used samplers need to be updated) due to an overflow within one
        // submission. Though sampler overflow is a very rare situation overall.
        bool sampler_overflowed;
        VkSampler shader_sampler = texture_cache_->UseSampler(
            shader_sampler_pair.first, sampler_overflowed);
        shader_sampler_pair.second = shader_sampler;
        if (shader_sampler == VK_NULL_HANDLE) {
          if (!sampler_overflowed || i) {
            // If !sampler_overflowed, just failed to create a sampler for some
            // reason.
            // If i == 1, an overflow has happened twice, can't recover from it
            // anymore (would enter an infinite loop otherwise if the number of
            // attempts was not limited to 2). Possibly too many unique samplers
            // in one draw, or failed to await submission completion.
            return false;
          }
          ++samplers_overflowed_count;
        }
      }
    }
    if (!samplers_overflowed_count) {
      break;
    }
    assert_zero(i);
    // Free space for as many samplers as how many haven't been allocated
    // successfully - obtain the submission index that needs to be awaited to
    // reuse `samplers_overflowed_count` slots. This must be done after all the
    // UseSampler calls, not inside the loop calling UseSampler, because earlier
    // UseSampler calls may "mark for deletion" some samplers that later
    // UseSampler calls in the loop may actually demand.
    uint64_t sampler_overflow_await_submission =
        texture_cache_->GetSubmissionToAwaitOnSamplerOverflow(
            samplers_overflowed_count);
    assert_true(sampler_overflow_await_submission <= GetCurrentSubmission());
    CheckSubmissionCompletionAndDeviceLoss(sampler_overflow_await_submission);
  }

  // Set up the render targets - this may perform dispatches and draws.
  reg::RB_DEPTHCONTROL normalized_depth_control =
      draw_util::GetNormalizedDepthControl(regs);
  uint32_t normalized_color_mask =
      pixel_shader ? draw_util::GetNormalizedColorMask(
                         regs, pixel_shader->writes_color_targets())
                   : 0;
  if (!render_target_cache_->Update(is_rasterization_done,
                                    normalized_depth_control,
                                    normalized_color_mask, *vertex_shader)) {
    return false;
  }

  // Create the pipeline (for this, need the render pass from the render target
  // cache), translating the shaders - doing this now to obtain the used
  // textures.
  // XeniaDestiny: a deferred creation handle - the pipeline may still be being
  // created on a creation thread until the submission ends.
  const VkPipeline* pipeline;
  const VulkanPipelineCache::PipelineLayoutProvider* pipeline_layout_provider;
  if (!pipeline_cache_->ConfigurePipeline(
          vertex_shader_translation, pixel_shader_translation,
          primitive_processing_result, normalized_depth_control,
          normalized_color_mask,
          render_target_cache_->last_update_render_pass_key(), pipeline,
          pipeline_layout_provider,
          // XeniaDestiny: a draw writing guest memory gets its pipeline now
          // (never skipped by vulkan_pipeline_wait_ms).
          vertex_shader->memexport_eM_written() != 0 ||
              (pixel_shader && pixel_shader->memexport_eM_written() != 0))) {
    return false;
  }

  // Update the textures before most other work in the submission because
  // samplers depend on this (and in case of sampler overflow in a submission,
  // submissions must be split) - may perform dispatches and copying.
  uint32_t used_texture_mask =
      vertex_shader->GetUsedTextureMaskAfterTranslation() |
      (pixel_shader != nullptr
           ? pixel_shader->GetUsedTextureMaskAfterTranslation()
           : 0);
  texture_cache_->RequestTextures(used_texture_mask);

  // Update the graphics pipeline, and if the new graphics pipeline has a
  // different layout, invalidate incompatible descriptor sets before updating
  // current_guest_graphics_pipeline_layout_.
  if (current_guest_graphics_pipeline_ != pipeline) {
    deferred_command_buffer_.CmdXdrBindPipelineHandle(
        VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    current_guest_graphics_pipeline_ = pipeline;
    current_external_graphics_pipeline_ = VK_NULL_HANDLE;
  }
  auto pipeline_layout =
      static_cast<const PipelineLayout*>(pipeline_layout_provider);
  if (current_guest_graphics_pipeline_layout_ != pipeline_layout) {
    if (current_guest_graphics_pipeline_layout_) {
      // Keep descriptor set layouts for which the new pipeline layout is
      // compatible with the previous one (pipeline layouts are compatible for
      // set N if set layouts 0 through N are compatible).
      uint32_t descriptor_sets_kept =
          uint32_t(SpirvShaderTranslator::kDescriptorSetCount);
      if (current_guest_graphics_pipeline_layout_
              ->descriptor_set_layout_textures_vertex_ref() !=
          pipeline_layout->descriptor_set_layout_textures_vertex_ref()) {
        descriptor_sets_kept = std::min(
            descriptor_sets_kept,
            uint32_t(SpirvShaderTranslator::kDescriptorSetTexturesVertex));
      }
      if (current_guest_graphics_pipeline_layout_
              ->descriptor_set_layout_textures_pixel_ref() !=
          pipeline_layout->descriptor_set_layout_textures_pixel_ref()) {
        descriptor_sets_kept = std::min(
            descriptor_sets_kept,
            uint32_t(SpirvShaderTranslator::kDescriptorSetTexturesPixel));
      }
    } else {
      // No or unknown pipeline layout previously bound - all bindings are in an
      // indeterminate state.
      current_graphics_descriptor_sets_bound_up_to_date_ = 0;
    }
    current_guest_graphics_pipeline_layout_ = pipeline_layout;
  }

  bool host_render_targets_used = render_target_cache_->GetPath() ==
                                  RenderTargetCache::Path::kHostRenderTargets;

  // Get dynamic rasterizer state.
  draw_util::ViewportInfo viewport_info;
  // Just handling maxViewportDimensions is enough - viewportBoundsRange[1] must
  // be at least 2 * max(maxViewportDimensions[0...1]) - 1, and
  // maxViewportDimensions must be greater than or equal to the size of the
  // largest possible framebuffer attachment (if the viewport has positive
  // offset and is between maxViewportDimensions and viewportBoundsRange[1],
  // GetHostViewportInfo will adjust ndc_scale/ndc_offset to clamp it, and the
  // clamped range will be outside the largest possible framebuffer anyway.
  // FIXME(Triang3l): Possibly handle maxViewportDimensions and
  // viewportBoundsRange separately because when using fragment shader
  // interlocks, framebuffers are not used, while the range may be wider than
  // dimensions? Though viewport bigger than 4096 - the smallest possible
  // maximum dimension (which is below the 8192 texture size limit on the Xbox
  // 360) - and with offset, is probably a situation that never happens in real
  // life. Or even disregard the viewport bounds range in the fragment shader
  // interlocks case completely - apply the viewport and the scissor offset
  // directly to pixel address and to things like ps_param_gen.
  uint32_t draw_resolution_scale_x = texture_cache_->draw_resolution_scale_x();
  uint32_t draw_resolution_scale_y = texture_cache_->draw_resolution_scale_y();
  draw_util::GetHostViewportInfo(
      regs, draw_resolution_scale_x, draw_resolution_scale_y, false,
      device_properties.maxViewportDimensions[0],
      device_properties.maxViewportDimensions[1], true,
      normalized_depth_control, false, host_render_targets_used,
      pixel_shader && pixel_shader->writes_depth(), viewport_info);

  // Update dynamic graphics pipeline state.
  UpdateDynamicState(viewport_info, primitive_polygonal,
                     normalized_depth_control, draw_resolution_scale_x,
                     draw_resolution_scale_y);

  // XeniaDestiny: ctl scalediag=<frames> (diagnostic, capped); also the draw
  // a psconst matched.
  bool xdr_sd_psconst = XdrGpu().ps_const_sd;
  XdrGpu().ps_const_sd = false;
  if (xdr_sd_psconst ||
      (XdrGpu().scale_diag_frames && XdrGpu().scale_diag_lines < 4000)) {
    ++XdrGpu().scale_diag_lines;
    const VulkanRenderTargetCache::Framebuffer* sd_fb =
        render_target_cache_->last_update_framebuffer();
    draw_util::Scissor sd_scissor;
    draw_util::GetScissor(regs, sd_scissor);
    std::string sd_tex;
    uint32_t sd_mask = used_texture_mask, sd_i;
    while (xe::bit_scan_forward(sd_mask, &sd_i)) {
      sd_mask &= ~(uint32_t(1) << sd_i);
      xenos::xe_gpu_texture_fetch_t f = regs.GetTextureFetch(sd_i);
      sd_tex += fmt::format(" t{}:{:08X}:{}x{}:f{}:d{}:s{}", sd_i,
                            uint32_t(f.base_address) << 12,
                            uint32_t(f.size_2d.width) + 1,
                            uint32_t(f.size_2d.height) + 1,
                            uint32_t(f.format), uint32_t(f.dimension),
                            int(texture_cache_->IsActiveTextureResolutionScaled(
                                sd_i)));
    }
    XELOGI(
        "XDR: sd draw surf {:08X} ci {:08X} di {:08X} fb {}x{} vp {},{} {}x{} "
        "ndc {:.4f} {:.4f} {:.4f} {:.4f} sc {},{} {}x{} vte {:08X} prim {} "
        "ps {:016X}{}",
        regs[XE_GPU_REG_RB_SURFACE_INFO], regs[XE_GPU_REG_RB_COLOR_INFO],
        regs[XE_GPU_REG_RB_DEPTH_INFO], sd_fb ? sd_fb->host_extent.width : 0,
        sd_fb ? sd_fb->host_extent.height : 0, viewport_info.xy_offset[0],
        viewport_info.xy_offset[1], viewport_info.xy_extent[0],
        viewport_info.xy_extent[1], viewport_info.ndc_scale[0],
        viewport_info.ndc_scale[1], viewport_info.ndc_offset[0],
        viewport_info.ndc_offset[1], sd_scissor.offset[0], sd_scissor.offset[1],
        sd_scissor.extent[0], sd_scissor.extent[1],
        regs[XE_GPU_REG_PA_CL_VTE_CNTL], uint32_t(prim_type),
        pixel_shader ? pixel_shader->ucode_data_hash() : 0, sd_tex);
  }

  auto vgt_draw_initiator = regs.Get<reg::VGT_DRAW_INITIATOR>();

  // Whether to load the guest 32-bit (usually big-endian) vertex index
  // indirectly in the vertex shader if full 32-bit indices are not supported by
  // the host.
  bool shader_32bit_index_dma =
      !device_properties.fullDrawIndexUint32 &&
      primitive_processing_result.index_buffer_type ==
          PrimitiveProcessor::ProcessedIndexBufferType::kGuestDMA &&
      vgt_draw_initiator.index_size == xenos::IndexFormat::kInt32 &&
      primitive_processing_result.host_vertex_shader_type ==
          Shader::HostVertexShaderType::kVertex;

  // Update system constants before uploading them.
  UpdateSystemConstantValues(primitive_polygonal, primitive_processing_result,
                             shader_32bit_index_dma, viewport_info,
                             used_texture_mask, normalized_depth_control,
                             normalized_color_mask);

  // Update uniform buffers and descriptor sets after binding the pipeline with
  // the new layout.
  if (!UpdateBindings(vertex_shader, pixel_shader)) {
    return false;
  }

  // Ensure vertex buffers are resident.
  // TODO(Triang3l): Cache residency for ranges in a way similar to how texture
  // validity is tracked.
  uint64_t vertex_buffers_resident[2] = {};
  for (const Shader::VertexBinding& vertex_binding :
       vertex_shader->vertex_bindings()) {
    uint32_t vfetch_index = vertex_binding.fetch_constant;
    if (vertex_buffers_resident[vfetch_index >> 6] &
        (uint64_t(1) << (vfetch_index & 63))) {
      continue;
    }
    xenos::xe_gpu_vertex_fetch_t vfetch_constant =
        regs.GetVertexFetch(vfetch_index);
    switch (vfetch_constant.type) {
      case xenos::FetchConstantType::kVertex:
        break;
      case xenos::FetchConstantType::kInvalidVertex:
        if (cvars::gpu_allow_invalid_fetch_constants) {
          break;
        }
        XELOGW(
            "Vertex fetch constant {} ({:08X} {:08X}) has \"invalid\" type! "
            "This "
            "is incorrect behavior, but you can try bypassing this by "
            "launching Xenia with --gpu_allow_invalid_fetch_constants=true.",
            vfetch_index, vfetch_constant.dword_0, vfetch_constant.dword_1);
        return false;
      default:
        XELOGW(
            "Vertex fetch constant {} ({:08X} {:08X}) is completely invalid!",
            vfetch_index, vfetch_constant.dword_0, vfetch_constant.dword_1);
        return false;
    }
    if (!shared_memory_->RequestRange(vfetch_constant.address << 2,
                                      vfetch_constant.size << 2)) {
      XELOGE(
          "Failed to request vertex buffer at 0x{:08X} (size {}) in the shared "
          "memory",
          vfetch_constant.address << 2, vfetch_constant.size << 2);
      return false;
    }
    vertex_buffers_resident[vfetch_index >> 6] |= uint64_t(1)
                                                  << (vfetch_index & 63);
  }
  if (XdrVtxDiagCap()) {
    // XeniaDestiny: vertex fetch range diagnostic (XDR_VTXDIAG).
    bool xdr_indexed = regs.Get<reg::VGT_DRAW_INITIATOR>().source_select ==
                           xenos::SourceSelect::kDMA &&
                       index_buffer_info && index_buffer_info->guest_base;
    XdrVertexDiag(
        regs, *memory_, *vertex_shader,
        pixel_shader ? pixel_shader->ucode_data_hash() : 0, xdr_indexed,
        xdr_indexed ? index_buffer_info->guest_base : 0,
        xdr_indexed ? index_buffer_info->length : 0,
        xdr_indexed &&
            index_buffer_info->format == xenos::IndexFormat::kInt32,
        xdr_indexed ? index_buffer_info->endianness : xenos::Endian::kNone,
        index_count);
  }

  // Synchronize the memory pages backing memory scatter export streams, and
  // calculate the range that includes the streams for the buffer barrier.
  uint32_t memexport_extent_start = UINT32_MAX, memexport_extent_end = 0;
  for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
    uint32_t memexport_range_base_bytes = memexport_range.base_address_dwords
                                          << 2;
    if (!shared_memory_->RequestRange(memexport_range_base_bytes,
                                      memexport_range.size_bytes)) {
      XELOGE(
          "Failed to request memexport stream at 0x{:08X} (size {}) in the "
          "shared memory",
          memexport_range_base_bytes, memexport_range.size_bytes);
      return false;
    }
    memexport_extent_start =
        std::min(memexport_extent_start, memexport_range_base_bytes);
    memexport_extent_end =
        std::max(memexport_extent_end,
                 memexport_range_base_bytes + memexport_range.size_bytes);
  }

  // Insert the shared memory barrier if needed.
  // TODO(Triang3l): Find some PM4 command that can be used for indication of
  // when memexports should be awaited instead of inserting the barrier in Use
  // every time if memory export was done in the previous draw?
  if (memexport_extent_start < memexport_extent_end) {
    shared_memory_->Use(
        VulkanSharedMemory::Usage::kGuestDrawReadWrite,
        std::make_pair(memexport_extent_start,
                       memexport_extent_end - memexport_extent_start));
  } else {
    shared_memory_->Use(VulkanSharedMemory::Usage::kRead);
  }

  // After all commands that may dispatch, copy or insert barriers, submit the
  // barriers (may end the render pass), and (re)enter the render pass before
  // drawing.
  SubmitBarriersAndEnterRenderTargetCacheRenderPass(
      render_target_cache_->last_update_render_pass(),
      render_target_cache_->last_update_framebuffer());

  // XeniaDestiny: a survey draw of a Xenos viz query counts its samples in a
  // host occlusion query slot of its own.
  bool xdr_viz_query = false;
  uint32_t xdr_viz_slot = 0;
  if (xdr_viz_query_pool_ != VK_NULL_HANDLE &&
      (xdr_viz_survey_draw_ || xdr_zpd_current_)) {
    XdrVizInstance* instance = nullptr;
    uint64_t instance_index = 0;
    if (xdr_viz_survey_draw_) {
      instance_index = xdr_viz_current_[xdr_viz_survey_id_ & 63];
      auto instance_it = xdr_viz_instances_.find(instance_index);
      if (instance_it != xdr_viz_instances_.end() &&
          instance_it->second.active) {
        instance = &instance_it->second;
        instance->surveyed = true;
      } else {
        instance_index = 0;
      }
    }
    XdrZpdReport* report = nullptr;
    if (xdr_zpd_current_) {
      auto report_it = xdr_zpd_reports_.find(xdr_zpd_current_);
      if (report_it != xdr_zpd_reports_.end()) {
        report = &report_it->second;
      }
    }
    if (instance || report) {
      if (xdr_viz_slot_alloc_ - xdr_viz_slot_free_ < kXdrVizQuerySlots) {
        xdr_viz_slot = uint32_t(xdr_viz_slot_alloc_ % kXdrVizQuerySlots);
        XdrVizSlot& slot = xdr_viz_slots_.emplace_back();
        slot.submission = GetCurrentSubmission();
        slot.instance = instance_index;
        slot.id = xdr_viz_survey_id_ & 63;
        slot.report = report ? xdr_zpd_current_ : 0;
        ++xdr_viz_slot_alloc_;
        if (instance) {
          ++instance->pending;
        }
        if (report) {
          ++report->pending;
        }
        xdr_viz_query = true;
        ++XdrGpu().host_queries;
      } else {
        // Out of slots: this draw can't be measured, keep it visible.
        if (instance) {
          instance->fallback = true;
        }
        if (report) {
          report->fallback = true;
        }
      }
    }
  }
  if (xdr_viz_query) {
    deferred_command_buffer_.CmdVkBeginQuery(xdr_viz_query_pool_, xdr_viz_slot,
                                             0);
  }

  // Draw.
  if (primitive_processing_result.index_buffer_type ==
          PrimitiveProcessor::ProcessedIndexBufferType::kNone ||
      shader_32bit_index_dma) {
    deferred_command_buffer_.CmdVkDraw(
        primitive_processing_result.host_draw_vertex_count, 1, 0, 0);
  } else {
    std::pair<VkBuffer, VkDeviceSize> index_buffer;
    switch (primitive_processing_result.index_buffer_type) {
      case PrimitiveProcessor::ProcessedIndexBufferType::kGuestDMA:
        index_buffer.first = shared_memory_->buffer();
        index_buffer.second = primitive_processing_result.guest_index_base;
        break;
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostConverted:
        index_buffer = primitive_processor_->GetConvertedIndexBuffer(
            primitive_processing_result.host_index_buffer_handle);
        break;
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostBuiltinForAuto:
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostBuiltinForDMA:
        index_buffer = primitive_processor_->GetBuiltinIndexBuffer(
            primitive_processing_result.host_index_buffer_handle);
        break;
      default:
        assert_unhandled_case(primitive_processing_result.index_buffer_type);
        return false;
    }
    deferred_command_buffer_.CmdVkBindIndexBuffer(
        index_buffer.first, index_buffer.second,
        primitive_processing_result.host_index_format ==
                xenos::IndexFormat::kInt16
            ? VK_INDEX_TYPE_UINT16
            : VK_INDEX_TYPE_UINT32);
    deferred_command_buffer_.CmdVkDrawIndexed(
        primitive_processing_result.host_draw_vertex_count, 1, 0, 0, 0);
  }
  if (xdr_viz_query) {
    deferred_command_buffer_.CmdVkEndQuery(xdr_viz_query_pool_, xdr_viz_slot);
  }
  if (!memexport_ranges_.empty()) {
    ++XdrGpu().memexport_draws;  // XeniaDestiny
  }

  // Invalidate textures in memexported memory and watch for changes.
  for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
    shared_memory_->RangeWrittenByGpu(memexport_range.base_address_dwords << 2,
                                      memexport_range.size_bytes);
  }

  return true;
}

bool VulkanCommandProcessor::IssueCopy() {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES
  // XeniaDestiny (DP-2): everything recorded so far is complete.
  deferred_command_buffer_.XdrStreamPublish();
  ++XdrFrame().resolves;  // XeniaDestiny (SC-B)

  if (!BeginSubmission(true)) {
    return false;
  }

  uint32_t written_address, written_length;
  VulkanRenderTargetCache::XdrResolveOut xdr_resolve_out;  // XeniaDestiny
  if (!render_target_cache_->Resolve(*memory_, *shared_memory_, *texture_cache_,
                                     written_address, written_length,
                                     &xdr_resolve_out)) {
    return false;
  }

  // XeniaDestiny: resolve diagnostics and CPU readback of small resolves
  // (XdrGpu rbk = the largest resolve in bytes that is read back; the guest
  // CPU then sees what the GPU wrote, as on the console).
  XdrGpuState& xdr = XdrGpu();
  ++xdr.resolves;
  if (xdr.scale_diag_frames && xdr.scale_diag_lines < 4000) {
    ++xdr.scale_diag_lines;
    const RegisterFile& sd_regs = *register_file_;
    XELOGI(
        "XDR: sd resolve {:08X} +{:X} scaled {} copy_ctl {:08X} dest_info "
        "{:08X} dest_pitch {:08X} surf {:08X} ci {:08X} di {:08X} window "
        "{:08X} {:08X} copy_dest_base {:08X}",
        written_address, written_length, int(xdr_resolve_out.written_scaled),
        sd_regs[XE_GPU_REG_RB_COPY_CONTROL],
        sd_regs[XE_GPU_REG_RB_COPY_DEST_INFO],
        sd_regs[XE_GPU_REG_RB_COPY_DEST_PITCH],
        sd_regs[XE_GPU_REG_RB_SURFACE_INFO], sd_regs[XE_GPU_REG_RB_COLOR_INFO],
        sd_regs[XE_GPU_REG_RB_DEPTH_INFO],
        sd_regs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL],
        sd_regs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR],
        sd_regs[XE_GPU_REG_RB_COPY_DEST_BASE]);
  }
  if (xdr.diag_frames_left) {
    const RegisterFile& rregs = *register_file_;
    XELOGI(
        "XDR: fd resolve {:08X} +{:X} copy_ctl {:08X} dest_info {:08X} "
        "dest_pitch {:08X} ci {:08X} di {:08X} surf {:08X} window {:08X}",
        written_address, written_length, rregs[XE_GPU_REG_RB_COPY_CONTROL],
        rregs[XE_GPU_REG_RB_COPY_DEST_INFO],
        rregs[XE_GPU_REG_RB_COPY_DEST_PITCH], rregs[XE_GPU_REG_RB_COLOR_INFO],
        rregs[XE_GPU_REG_RB_DEPTH_INFO], rregs[XE_GPU_REG_RB_SURFACE_INFO],
        rregs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR]);
  }
  bool xdr_rbk = xdr.resolve_readback_max && written_length &&
                 written_length <= xdr.resolve_readback_max &&
                 written_length <= (16u << 20);
  // XeniaDestiny: resolves to 3D / array destinations (Destiny's colour
  // grading LUT, 16 slices into a 16x16x16 volume) stay unscaled: a scaled
  // volume LUT holds intermediate entries and its highlights turned cyan.
  // The range is unmarked as scaled now (textures there load unscaled from the
  // shared memory) and the scaled result is read back, reduced to one texel
  // per guest texel and written to guest memory (then uploaded) - a frame or
  // two late, which a LUT tolerates.
  // XeniaDestiny (2026-10-14, NOTES_E3): with ctl volunscaled (default 1),
  // together with 3D textures never being scaled (TextureCache) and the
  // shared memory copy invalidated after the readback (XdrRbkWriteGuest).
  bool xdr_keep_unscaled = XdrGpu().vol_unscaled &&
                           xdr_resolve_out.written_scaled &&
                           xdr_resolve_out.copy_dest_info.copy_dest_array &&
                           written_length;
  if (xdr_keep_unscaled) {
    texture_cache_->XdrUnmarkRangeScaledResolved(written_address,
                                                 written_length);
    xdr_rbk = written_length <= (1u << 20);
    static uint32_t xdr_keep_lines = 0;
    if (xdr_keep_lines < 40) {
      ++xdr_keep_lines;
      XELOGI("XDR: 3D resolve kept unscaled {:08X} +{:X} still scaled {} rbk {}",
             written_address, written_length,
             int(texture_cache_->XdrIsRangeScaledResolved(written_address,
                                                          written_length)),
             int(xdr_rbk));
    }
  }
  // XeniaDestiny: with draw resolution scaling the resolve wrote the scaled
  // resolve buffer (the one current in the texture cache), not the shared
  // memory: copy the scaled bytes back and keep one host sample per guest texel
  // (XdrRbkDownscale) when writing guest memory.
  VkBuffer xdr_rbk_source = shared_memory_->buffer();
  VkDeviceSize xdr_rbk_source_offset = written_address;
  uint32_t xdr_rbk_copy_length = written_length;
  uint32_t xdr_rbk_scale_x = 1, xdr_rbk_scale_y = 1, xdr_rbk_texel_log2 = 0;
  // 0: keep one host texel; 1 / 2: average float32 components, stored
  // little-endian / byte-swapped (8in32).
  uint32_t xdr_rbk_average_f32 = 0;
  if (xdr_rbk && xdr_resolve_out.written_scaled) {
    xdr_rbk = false;
    const FormatInfo* dest_format_info = FormatInfo::Get(xenos::TextureFormat(
        uint32_t(xdr_resolve_out.copy_dest_info.copy_dest_format)));
    uint32_t texel_log2 =
        xe::log2_floor(std::max(dest_format_info->bits_per_pixel >> 3, 1u));
    // 128 bytes per scaled-addressing group up to 32bpp, 64 for 64 / 128bpp.
    uint32_t group_mask = (texel_log2 <= 2 ? 128u : 64u) - 1;
    uint32_t scale_x = texture_cache_->draw_resolution_scale_x();
    uint32_t scale_y = texture_cache_->draw_resolution_scale_y();
    uint64_t scaled_start = uint64_t(written_address) * scale_x * scale_y;
    uint64_t buffer_base =
        texture_cache_->GetCurrentScaledResolveBufferBaseOffset();
    VkBuffer scaled_buffer = texture_cache_->GetCurrentScaledResolveBuffer();
    if (texel_log2 <= 4 && !(written_address & group_mask) &&
        !(written_length & group_mask) && scaled_buffer != VK_NULL_HANDLE &&
        scaled_start >= buffer_base) {
      xdr_rbk = true;
      xdr_rbk_source = scaled_buffer;
      xdr_rbk_source_offset = scaled_start - buffer_base;
      xdr_rbk_copy_length = written_length * scale_x * scale_y;
      xdr_rbk_scale_x = scale_x;
      xdr_rbk_scale_y = scale_y;
      xdr_rbk_texel_log2 = texel_log2;
      xenos::TextureFormat dest_format = xenos::TextureFormat(
          uint32_t(xdr_resolve_out.copy_dest_info.copy_dest_format));
      uint32_t dest_endian =
          uint32_t(xdr_resolve_out.copy_dest_info.copy_dest_endian);
      if ((dest_format == xenos::TextureFormat::k_32_FLOAT ||
           dest_format == xenos::TextureFormat::k_32_32_FLOAT ||
           dest_format == xenos::TextureFormat::k_32_32_32_32_FLOAT) &&
          (dest_endian == 0 || dest_endian == 2)) {
        xdr_rbk_average_f32 = dest_endian == 2 ? 2 : 1;
      }
    } else {
      static uint32_t xdr_rbk_skip_lines = 0;
      if (xdr_rbk_skip_lines < 20) {
        ++xdr_rbk_skip_lines;
        XELOGW(
            "XDR: scaled resolve readback skipped: {:08X} +{:X} texel 2^{} "
            "buffer {}",
            written_address, written_length, texel_log2,
            scaled_buffer != VK_NULL_HANDLE ? "ok" : "none");
      }
    }
  }
  if (xdr_rbk && xdr.resolve_readback_async &&
      xdr_rbk_copy_length <= kXdrRbkRingSize / 4) {
    xdr_rbk = false;
    const ui::vulkan::VulkanDevice* const rb_device = GetVulkanDevice();
    const ui::vulkan::VulkanDevice::Functions& rb_dfn = rb_device->functions();
    if (xdr_rbk_ring_ == VK_NULL_HANDLE) {
      if (ui::vulkan::util::CreateDedicatedAllocationBuffer(
              rb_device, kXdrRbkRingSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
              ui::vulkan::util::MemoryPurpose::kReadback, xdr_rbk_ring_,
              xdr_rbk_ring_memory_)) {
        if (rb_dfn.vkMapMemory(rb_device->device(), xdr_rbk_ring_memory_, 0,
                               VK_WHOLE_SIZE, 0,
                               &xdr_rbk_ring_mapping_) != VK_SUCCESS) {
          xdr_rbk_ring_mapping_ = nullptr;
        }
      }
    }
    if (xdr_rbk_ring_mapping_) {
      // Contiguous space in the ring (skip the tail end if it doesn't fit).
      uint32_t length_aligned = xe::align(xdr_rbk_copy_length, uint32_t(256));
      uint64_t head = xdr_rbk_ring_head_;
      uint64_t offset_in_ring = head % kXdrRbkRingSize;
      if (offset_in_ring + length_aligned > kXdrRbkRingSize) {
        head += kXdrRbkRingSize - offset_in_ring;
        offset_in_ring = 0;
      }
      if (head + length_aligned - xdr_rbk_ring_tail_ > kXdrRbkRingSize) {
        XdrRbkHarvest();
      }
      if (head + length_aligned - xdr_rbk_ring_tail_ <= kXdrRbkRingSize &&
          BeginSubmission(true)) {
        xdr_rbk_ring_head_ = head + length_aligned;
        if (xdr_rbk_scale_x * xdr_rbk_scale_y <= 1) {
          shared_memory_->Use(VulkanSharedMemory::Usage::kRead);
        }
        SubmitBarriers(true);
        VkBufferCopy* rb_region =
            deferred_command_buffer_.CmdCopyBufferEmplace(xdr_rbk_source,
                                                          xdr_rbk_ring_, 1);
        rb_region->srcOffset = xdr_rbk_source_offset;
        rb_region->dstOffset = offset_in_ring;
        rb_region->size = xdr_rbk_copy_length;
        PushBufferMemoryBarrier(xdr_rbk_ring_, offset_in_ring,
                                xdr_rbk_copy_length,
                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_HOST_BIT,
                                VK_ACCESS_TRANSFER_WRITE_BIT,
                                VK_ACCESS_HOST_READ_BIT);
        XdrRbkPending& pending = xdr_rbk_pending_.emplace_back();
        pending.submission = GetCurrentSubmission();
        pending.ring_offset = head;
        pending.guest_address = written_address;
        pending.length = written_length;
        pending.copy_length = xdr_rbk_copy_length;
        pending.scale_x = uint8_t(xdr_rbk_scale_x);
        pending.scale_y = uint8_t(xdr_rbk_scale_y);
        pending.texel_log2 = uint8_t(xdr_rbk_texel_log2);
        pending.keep_unscaled = xdr_keep_unscaled;
        pending.average_f32 = uint8_t(xdr_rbk_average_f32);
      }
    }
  }
  // XeniaDestiny: ctl edramdump=<address> (diagnostic, synchronous, one shot).
  if (xdr.edram_dump_address && written_length &&
      xdr.edram_dump_address >= written_address &&
      xdr.edram_dump_address - written_address < written_length) {
    xdr.edram_dump_address = 0;
    const ui::vulkan::VulkanDevice* const ed_device = GetVulkanDevice();
    const ui::vulkan::VulkanDevice::Functions& ed_dfn = ed_device->functions();
    VkDeviceSize ed_length =
        VkDeviceSize(xenos::kEdramSizeBytes) *
        texture_cache_->draw_resolution_scale_x() *
        texture_cache_->draw_resolution_scale_y();
    VkBuffer ed_buffer = VK_NULL_HANDLE;
    VkDeviceMemory ed_memory = VK_NULL_HANDLE;
    const char* ed_dir = std::getenv("XDR_DUMP_DIR");
    if (ed_dir &&
        ui::vulkan::util::CreateDedicatedAllocationBuffer(
            ed_device, ed_length, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            ui::vulkan::util::MemoryPurpose::kReadback, ed_buffer,
            ed_memory) &&
        BeginSubmission(true)) {
      VkBuffer ed_source = render_target_cache_->edram_buffer();
      PushBufferMemoryBarrier(
          ed_source, 0, VK_WHOLE_SIZE,
          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
          VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_IGNORED,
          VK_QUEUE_FAMILY_IGNORED, false);
      SubmitBarriers(true);
      VkBufferCopy* ed_region =
          deferred_command_buffer_.CmdCopyBufferEmplace(ed_source, ed_buffer, 1);
      ed_region->srcOffset = 0;
      ed_region->dstOffset = 0;
      ed_region->size = ed_length;
      PushBufferMemoryBarrier(ed_source, 0, VK_WHOLE_SIZE,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                              VK_ACCESS_TRANSFER_READ_BIT, 0,
                              VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                              false);
      PushBufferMemoryBarrier(ed_buffer, 0, VK_WHOLE_SIZE,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_HOST_BIT,
                              VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_HOST_READ_BIT);
      SubmitBarriers(true);
      void* ed_mapping;
      if (AwaitAllQueueOperationsCompletion() &&
          ed_dfn.vkMapMemory(ed_device->device(), ed_memory, 0, VK_WHOLE_SIZE,
                             0, &ed_mapping) == VK_SUCCESS) {
        VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = ed_memory;
        range.size = VK_WHOLE_SIZE;
        ed_dfn.vkInvalidateMappedMemoryRanges(ed_device->device(), 1, &range);
        std::string ed_path =
            fmt::format("{}/edram_{:08X}.bin", ed_dir, written_address);
        if (FILE* f = std::fopen(ed_path.c_str(), "wb")) {
          std::fwrite(ed_mapping, 1, size_t(ed_length), f);
          std::fclose(f);
        }
        XELOGI("XDR: edramdump {} after the resolve to {:08X}", ed_path,
               written_address);
        ed_dfn.vkUnmapMemory(ed_device->device(), ed_memory);
      }
    }
    ui::vulkan::util::DestroyAndNullHandle(ed_dfn.vkDestroyBuffer,
                                           ed_device->device(), ed_buffer);
    ui::vulkan::util::DestroyAndNullHandle(ed_dfn.vkFreeMemory,
                                           ed_device->device(), ed_memory);
  }
  // XeniaDestiny: ctl sbdump=<address> (diagnostic, synchronous, one shot).
  if (xdr.sb_dump_address && written_length &&
      (!xdr.sb_dump_length || xdr.sb_dump_length == written_length) &&
      xdr.sb_dump_address >= written_address &&
      xdr.sb_dump_address - written_address < written_length &&
      !(xdr.sb_dump_skip && xdr.sb_dump_skip--)) {
    uint32_t sb_address = xdr.sb_dump_address;
    xdr.sb_dump_address = 0;
    VkBuffer sb_source = shared_memory_->buffer();
    VkDeviceSize sb_offset = written_address;
    uint32_t sb_area = 1;
    if (xdr_resolve_out.written_scaled) {
      sb_area = texture_cache_->draw_resolution_scale_x() *
                texture_cache_->draw_resolution_scale_y();
      sb_source = texture_cache_->GetCurrentScaledResolveBuffer();
      sb_offset = uint64_t(written_address) * sb_area -
                  texture_cache_->GetCurrentScaledResolveBufferBaseOffset();
    }
    uint32_t sb_length = written_length * sb_area;
    const ui::vulkan::VulkanDevice* const sb_device = GetVulkanDevice();
    const ui::vulkan::VulkanDevice::Functions& sb_dfn = sb_device->functions();
    VkBuffer sb_buffer = VK_NULL_HANDLE;
    VkDeviceMemory sb_memory = VK_NULL_HANDLE;
    const char* sb_dir = std::getenv("XDR_DUMP_DIR");
    if (sb_dir && sb_source != VK_NULL_HANDLE &&
        ui::vulkan::util::CreateDedicatedAllocationBuffer(
            sb_device, sb_length, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            ui::vulkan::util::MemoryPurpose::kReadback, sb_buffer,
            sb_memory) &&
        BeginSubmission(true)) {
      if (sb_area == 1) {
        shared_memory_->Use(VulkanSharedMemory::Usage::kRead);
      }
      SubmitBarriers(true);
      VkBufferCopy* sb_region =
          deferred_command_buffer_.CmdCopyBufferEmplace(sb_source, sb_buffer, 1);
      sb_region->srcOffset = sb_offset;
      sb_region->dstOffset = 0;
      sb_region->size = sb_length;
      PushBufferMemoryBarrier(sb_buffer, 0, VK_WHOLE_SIZE,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_HOST_BIT,
                              VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_HOST_READ_BIT);
      SubmitBarriers(true);
      void* sb_mapping;
      if (AwaitAllQueueOperationsCompletion() &&
          sb_dfn.vkMapMemory(sb_device->device(), sb_memory, 0, VK_WHOLE_SIZE,
                             0, &sb_mapping) == VK_SUCCESS) {
        VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        range.memory = sb_memory;
        range.size = VK_WHOLE_SIZE;
        sb_dfn.vkInvalidateMappedMemoryRanges(sb_device->device(), 1, &range);
        std::string sb_path =
            fmt::format("{}/sbdump_{:08X}.bin", sb_dir, written_address);
        if (FILE* f = std::fopen(sb_path.c_str(), "wb")) {
          std::fwrite(sb_mapping, 1, sb_length, f);
          std::fclose(f);
        }
        const RegisterFile& sb_regs = *register_file_;
        XELOGI(
            "XDR: sbdump {} for {:08X}: written {:08X} +{:X} scale area {} "
            "dest_info {:08X} dest_pitch {:08X} copy_dest_base {:08X}",
            sb_path, sb_address, written_address, written_length, sb_area,
            xdr_resolve_out.copy_dest_info.value,
            sb_regs[XE_GPU_REG_RB_COPY_DEST_PITCH],
            sb_regs[XE_GPU_REG_RB_COPY_DEST_BASE]);
        sb_dfn.vkUnmapMemory(sb_device->device(), sb_memory);
      }
    }
    ui::vulkan::util::DestroyAndNullHandle(sb_dfn.vkDestroyBuffer,
                                           sb_device->device(), sb_buffer);
    ui::vulkan::util::DestroyAndNullHandle(sb_dfn.vkFreeMemory,
                                           sb_device->device(), sb_memory);
  }
  if (xdr_rbk) {
    const ui::vulkan::VulkanDevice* const rb_device = GetVulkanDevice();
    const ui::vulkan::VulkanDevice::Functions& rb_dfn = rb_device->functions();
    if (xdr_rbk_size_ < xdr_rbk_copy_length) {
      ui::vulkan::util::DestroyAndNullHandle(rb_dfn.vkDestroyBuffer,
                                             rb_device->device(),
                                             xdr_rbk_buffer_);
      ui::vulkan::util::DestroyAndNullHandle(
          rb_dfn.vkFreeMemory, rb_device->device(), xdr_rbk_memory_);
      xdr_rbk_size_ = 0;
      uint32_t size = std::max(xdr_rbk_copy_length, uint32_t(64 << 10));
      if (ui::vulkan::util::CreateDedicatedAllocationBuffer(
              rb_device, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
              ui::vulkan::util::MemoryPurpose::kReadback, xdr_rbk_buffer_,
              xdr_rbk_memory_)) {
        xdr_rbk_size_ = size;
      }
    }
    if (xdr_rbk_size_ >= xdr_rbk_copy_length && BeginSubmission(true)) {
      if (xdr_rbk_scale_x * xdr_rbk_scale_y <= 1) {
        shared_memory_->Use(VulkanSharedMemory::Usage::kRead);
      }
      SubmitBarriers(true);
      VkBufferCopy* rb_region = deferred_command_buffer_.CmdCopyBufferEmplace(
          xdr_rbk_source, xdr_rbk_buffer_, 1);
      rb_region->srcOffset = xdr_rbk_source_offset;
      rb_region->dstOffset = 0;
      rb_region->size = xdr_rbk_copy_length;
      PushBufferMemoryBarrier(xdr_rbk_buffer_, 0, VK_WHOLE_SIZE,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_HOST_BIT,
                              VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_HOST_READ_BIT);
      SubmitBarriers(true);
      if (AwaitAllQueueOperationsCompletion()) {
        void* rb_mapping;
        if (rb_dfn.vkMapMemory(rb_device->device(), xdr_rbk_memory_, 0,
                               VK_WHOLE_SIZE, 0,
                               &rb_mapping) == VK_SUCCESS) {
          VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
          range.memory = xdr_rbk_memory_;
          range.offset = 0;
          range.size = VK_WHOLE_SIZE;
          rb_dfn.vkInvalidateMappedMemoryRanges(rb_device->device(), 1,
                                                &range);
          XdrRbkWriteGuest(written_address, written_length, rb_mapping,
                           xdr_rbk_scale_x, xdr_rbk_scale_y,
                           xdr_rbk_texel_log2, xdr_keep_unscaled,
                           xdr_rbk_average_f32);
          rb_dfn.vkUnmapMemory(rb_device->device(), xdr_rbk_memory_);
          ++xdr.resolves_read_back;
          xdr.resolve_bytes_read_back += written_length;
        }
      }
    }
  }

  return true;
}

// XeniaDestiny: writes a resolve read back from the GPU to guest memory. With
// draw resolution scaling (scale_x * scale_y > 1), the source is the scaled
// resolve buffer's layout (texture_address.xesli,
// XeniaTextureGetResolutionScaledAddressing: each guest group of 128 bytes, 64
// for 64 / 128bpp texels, is followed by its scale_x * scale_y host groups of the
// same shape), and one host texel per guest texel is kept - the top-left one
// of its scale_x x scale_y block, as xenia-canary's resolve_downscale.cs.xesl
// by default. A pure relocation, so any format. keep_unscaled: the range stays
// unmarked as resolution-scaled (3D destinations, see IssueCopy).
void VulkanCommandProcessor::XdrRbkWriteGuest(uint32_t guest_address,
                                              uint32_t length,
                                              const void* source,
                                              uint32_t scale_x,
                                              uint32_t scale_y,
                                              uint32_t texel_log2,
                                              bool keep_unscaled,
                                              uint32_t average_f32) {
  uint8_t* dest = memory_->TranslatePhysical<uint8_t*>(guest_address);
  if (scale_x * scale_y <= 1) {
    std::memcpy(dest, source, length);
    return;
  }
  const uint8_t* source_bytes = static_cast<const uint8_t*>(source);
  uint32_t group_log2 = texel_log2 <= 2 ? 7 : 6;
  uint32_t group_bytes = uint32_t(1) << group_log2;
  uint32_t group_blocks_x_log2 = texel_log2 >= 3 ? 5 - texel_log2 : 4;
  uint32_t group_blocks_y_log2 = 3 - std::min(texel_log2, uint32_t(2));
  uint32_t group_width_bytes_log2 = group_blocks_x_log2 + texel_log2;
  uint32_t texel_bytes = uint32_t(1) << texel_log2;
  // The top-left host texel of each guest texel: for anything computed from
  // the pixel position (ps_param_gen = floor(host position) / scale), that is
  // exactly the guest texel's value (the centre one is half a texel off).
  uint32_t sample_x = 0, sample_y = 0;
  size_t group_bytes_scaled = size_t(group_bytes) * scale_x * scale_y;
  uint32_t group_count = length >> group_log2;
  uint32_t group_texels = group_bytes >> texel_log2;
  // XeniaDestiny (DP-1, research/perf/NOTES_DP.md): every group has the same
  // layout, so the source offset of each of its texels is computed once per
  // call (a profile at a busy view: 4 % of the command processor thread went
  // to the per-texel computation below).
  if (!average_f32 && cvars::xdr_register_bulk) {
    uint32_t texel_source_offsets[128];
    for (uint32_t b = 0; b < group_texels; ++b) {
      uint32_t px, py;
      switch (texel_log2) {
        case 0:
          px = (b & 7) | (((b >> 6) & 1) << 3);
          py = ((b >> 4) & 1) | (((b >> 3) & 1) << 1) | (((b >> 5) & 1) << 2);
          break;
        case 1:
          px = (b & 7) | (((b >> 5) & 1) << 3);
          py = (b >> 3) & 3;
          break;
        case 2:
          px = (b & 3) | (((b >> 3) & 3) << 2);
          py = (b >> 2) & 1;
          break;
        case 3:
          px = (b & 1) | (((b >> 2) & 1) << 1);
          py = (b >> 1) & 1;
          break;
        default:
          px = (b >> 1) & 1;
          py = b & 1;
          break;
      }
      uint32_t host_x = px * scale_x + sample_x;
      uint32_t host_y = py * scale_y + sample_y;
      uint32_t host_group_index = (host_x >> group_blocks_x_log2) * scale_y +
                                  (host_y >> group_blocks_y_log2);
      uint32_t pos_x = host_x & ((uint32_t(1) << group_blocks_x_log2) - 1);
      uint32_t pos_y = host_y & ((uint32_t(1) << group_blocks_y_log2) - 1);
      texel_source_offsets[b] =
          (host_group_index << (group_width_bytes_log2 + group_blocks_y_log2)) |
          (pos_y << group_width_bytes_log2) | (pos_x << texel_log2);
    }
    auto copy_groups = [&](auto texel_type) {
      using Texel = decltype(texel_type);
      for (uint32_t group = 0; group < group_count; ++group) {
        const uint8_t* group_source = source_bytes + group * group_bytes_scaled;
        uint8_t* group_dest = dest + (size_t(group) << group_log2);
        for (uint32_t b = 0; b < group_texels; ++b) {
          std::memcpy(group_dest + b * sizeof(Texel),
                      group_source + texel_source_offsets[b], sizeof(Texel));
        }
      }
    };
    struct Texel128 {
      uint64_t lo, hi;
    };
    switch (texel_log2) {
      case 0:
        copy_groups(uint8_t());
        break;
      case 1:
        copy_groups(uint16_t());
        break;
      case 2:
        copy_groups(uint32_t());
        break;
      case 3:
        copy_groups(uint64_t());
        break;
      default:
        copy_groups(Texel128());
        break;
    }
  } else
  for (uint32_t group = 0; group < group_count; ++group) {
    const uint8_t* group_source = source_bytes + group * group_bytes_scaled;
    uint8_t* group_dest = dest + (size_t(group) << group_log2);
    for (uint32_t b = 0; b < group_texels; ++b) {
      // The guest texel's position in its group from the tiled address bits.
      uint32_t px, py;
      switch (texel_log2) {
        case 0:  // X0 X1 X2 Y1 Y0 Y2 X3
          px = (b & 7) | (((b >> 6) & 1) << 3);
          py = ((b >> 4) & 1) | (((b >> 3) & 1) << 1) | (((b >> 5) & 1) << 2);
          break;
        case 1:  // X0 X1 X2 Y0 Y1 X3
          px = (b & 7) | (((b >> 5) & 1) << 3);
          py = (b >> 3) & 3;
          break;
        case 2:  // X0 X1 Y0 X2 X3
          px = (b & 3) | (((b >> 3) & 3) << 2);
          py = (b >> 2) & 1;
          break;
        case 3:  // 64bpp: X0 Y0 X1
          px = (b & 1) | (((b >> 2) & 1) << 1);
          py = (b >> 1) & 1;
          break;
        default:  // 128bpp: Y0 X0 (Destiny's auto-exposure strips, X136)
          px = (b >> 1) & 1;
          py = b & 1;
          break;
      }
      auto host_offset = [&](uint32_t host_x, uint32_t host_y) {
        uint32_t host_group_index = (host_x >> group_blocks_x_log2) * scale_y +
                                    (host_y >> group_blocks_y_log2);
        uint32_t pos_x = host_x & ((uint32_t(1) << group_blocks_x_log2) - 1);
        uint32_t pos_y = host_y & ((uint32_t(1) << group_blocks_y_log2) - 1);
        return (host_group_index
                << (group_width_bytes_log2 + group_blocks_y_log2)) |
               (pos_y << group_width_bytes_log2) | (pos_x << texel_log2);
      };
      uint8_t* texel_dest = group_dest + (size_t(b) << texel_log2);
      if (average_f32) {
        // Float32 components (1 / 2 / 4 per texel): the mean of the
        // scale_x * scale_y host texels. Each host texel of a reduction pass
        // (Destiny's luminance chain down to 1x1) covers only its part of the
        // guest texel's footprint, so one of them is a partial average - the
        // auto-exposure read a corner of the view (2x / 3x over-exposed).
        for (uint32_t c = 0; c < (texel_bytes >> 2); ++c) {
          double sum = 0.0;
          for (uint32_t sy = 0; sy < scale_y; ++sy) {
            for (uint32_t sx = 0; sx < scale_x; ++sx) {
              uint32_t u;
              std::memcpy(&u,
                          group_source +
                              host_offset(px * scale_x + sx, py * scale_y + sy) +
                              c * 4,
                          4);
              if (average_f32 == 2) {
                u = xe::byte_swap(u);
              }
              float f;
              std::memcpy(&f, &u, 4);
              sum += f;
            }
          }
          float mean = float(sum / double(scale_x * scale_y));
          uint32_t u;
          std::memcpy(&u, &mean, 4);
          if (average_f32 == 2) {
            u = xe::byte_swap(u);
          }
          std::memcpy(texel_dest + c * 4, &u, 4);
        }
        continue;
      }
      std::memcpy(texel_dest,
                  group_source + host_offset(px * scale_x + sample_x,
                                             py * scale_y + sample_y),
                  texel_bytes);
    }
  }
  // The write above went through the GPU write watches, which unmarked the
  // range as resolution-scaled (TextureCache::ScaledResolveGlobalWatchCallback)
  // so textures there would be loaded unscaled from the shared memory - stale,
  // since scaled resolves only write the scaled buffer, and a frame or two
  // later than the resolve, by which time the game may have resolved
  // something else to the same pages (Destiny's UI bars at 13683000 vanished).
  // The GPU's data stays the scaled copy: mark the range resolved again.
  if (!keep_unscaled) {
    texture_cache_->MarkRangeAsResolved(guest_address, length);
  } else {
    // XeniaDestiny (NOTES_E3): the range stays unscaled, so textures there are
    // loaded from the shared memory - whose GPU copy the scaled resolve marked
    // GPU-written without writing it. Invalidate it so the next RequestRange
    // (the next resolve to these pages, or the texture load) uploads what was
    // just written; without this the LUT was black (run
    // 20261014T162010Z-e3-s2d).
    shared_memory_->MemoryInvalidationCallback(guest_address, length, true);
  }
}

// XeniaDestiny (XTC-FPS, VRAM-1): this process's usage and the budget of the
// device-local heaps (VK_EXT_memory_budget; over the budget the driver moves
// allocations to system memory). False without the extension.
bool VulkanCommandProcessor::XdrQueryLocalBudget(uint64_t& usage_out,
                                                 uint64_t& budget_out,
                                                 std::string* heaps_out) {
  usage_out = 0;
  budget_out = 0;
  const ui::vulkan::VulkanDevice* const device = GetVulkanDevice();
  const ui::vulkan::VulkanInstance* const instance = device->vulkan_instance();
  if (!device->extensions().ext_EXT_memory_budget ||
      !instance->extensions().ext_1_1_KHR_get_physical_device_properties2) {
    if (heaps_out) {
      *heaps_out = "no VK_EXT_memory_budget";
    }
    return false;
  }
  VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
  VkPhysicalDeviceMemoryProperties2 properties = {
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
  properties.pNext = &budget;
  instance->functions().vkGetPhysicalDeviceMemoryProperties2(
      device->physical_device(), &properties);
  for (uint32_t i = 0; i < properties.memoryProperties.memoryHeapCount; ++i) {
    const VkMemoryHeap& heap = properties.memoryProperties.memoryHeaps[i];
    bool local = (heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
    if (local) {
      usage_out += budget.heapUsage[i];
      budget_out += budget.heapBudget[i];
    }
    if (heaps_out) {
      *heaps_out += fmt::format("{}heap {}{} {} / {} MB (size {})",
                                heaps_out->empty() ? "" : ", ", i,
                                local ? " local" : "", budget.heapUsage[i] >> 20,
                                budget.heapBudget[i] >> 20, heap.size >> 20);
    }
  }
  return true;
}

// XeniaDestiny (XTC-FPS, VRAM-1): one "XDR: vram" line (--xdr_vram_log): the
// driver's view of this process's video memory and what Xenia itself holds
// there.
void VulkanCommandProcessor::XdrLogVram() {
  std::string heaps;
  uint64_t usage, budget;
  XdrQueryLocalBudget(usage, budget, &heaps);
  const XdrVramStats& vram = XdrVram();
  // The texture cache's VMA blocks (textures, simple scaled resolve buffers):
  // block bytes include the free space VMA keeps.
  uint64_t vma_blocks = 0, vma_allocations = 0;
  if (texture_cache_ && texture_cache_->XdrVmaAllocator()) {
    VmaBudget vma_budgets[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(texture_cache_->XdrVmaAllocator(), vma_budgets);
    const VkPhysicalDeviceMemoryProperties* memory_properties = nullptr;
    vmaGetMemoryProperties(texture_cache_->XdrVmaAllocator(),
                           &memory_properties);
    for (uint32_t i = 0; memory_properties &&
                         i < memory_properties->memoryHeapCount;
         ++i) {
      if (memory_properties->memoryHeaps[i].flags &
          VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
        vma_blocks += vma_budgets[i].statistics.blockBytes;
        vma_allocations += vma_budgets[i].statistics.allocationBytes;
      }
    }
  }
  XELOGI(
      "XDR: vram swap {}: {}; render targets {} ({} MB, {} created, map {}, "
      "pending free {}, trimmed {} / {} MB), textures {} ({} MB, vma {} / {} "
      "MB), scaled resolve {} MB ({}, released {}, pending free {}), shared "
      "memory {} MB",
      xdr_swap_count_, heaps, vram.render_target_count,
      vram.render_target_bytes >> 20, vram.render_targets_created,
      render_target_cache_ ? render_target_cache_->XdrRenderTargetMapSize() : 0,
      render_target_cache_ ? render_target_cache_->XdrPendingDestroyCount() : 0,
      xdr_trim_rt_total_, xdr_trim_rt_bytes_total_ >> 20,
      texture_cache_ ? texture_cache_->XdrTextureCount() : 0,
      texture_cache_ ? texture_cache_->XdrTexturesHostMemoryUsage() >> 20 : 0,
      vma_allocations >> 20, vma_blocks >> 20,
      texture_cache_ ? texture_cache_->XdrScaledResolveCommittedBytes() >> 20
                     : 0,
      texture_cache_ && texture_cache_->XdrScaledResolveSparse() ? "sparse"
                                                                 : "buffers",
      texture_cache_ ? texture_cache_->XdrScaledResolveHeapsReleased() : 0,
      texture_cache_ ? texture_cache_->XdrScaledResolveHeapsPendingFree() : 0,
      shared_memory_ ? shared_memory_->XdrCommittedBytes() >> 20 : 0);
}

// XeniaDestiny (VRAM-1): the idle time for this trim (--xdr_vram_prune_pct,
// --xdr_rt_cache_limit_mb shorten it under memory pressure); the trim runs at
// this frame's end (EndSubmission).
void VulkanCommandProcessor::XdrCheckVramPrune() {
  uint32_t idle = cvars::xdr_vram_trim_idle_frames;
  if (!idle) {
    return;
  }
  xdr_trim_why_ = "idle";
  constexpr uint32_t kPressureIdleFrames = 90;
  bool rt_over_limit = cvars::xdr_rt_cache_limit_mb &&
                       XdrVram().render_target_bytes >
                           (uint64_t(cvars::xdr_rt_cache_limit_mb) << 20);
  if (rt_over_limit) {
    idle = std::min(idle, kPressureIdleFrames);
    xdr_trim_why_ = "rt limit";
  }
  uint64_t usage, budget;
  bool known = XdrQueryLocalBudget(usage, budget) && budget;
  // XeniaDestiny (VRAM-2): no trim while the card has room.
  if (cvars::xdr_vram_trim_min_pct && known && !rt_over_limit &&
      usage * 100 <= budget * cvars::xdr_vram_trim_min_pct) {
    return;
  }
  if (known && cvars::xdr_vram_trim_min_pct && !rt_over_limit) {
    xdr_trim_why_ = "pressure";
  }
  if (cvars::xdr_vram_prune_pct && known &&
      usage * 100 > budget * cvars::xdr_vram_prune_pct) {
    idle = std::min(idle, kPressureIdleFrames);
    xdr_trim_why_ = "over budget";
  }
  xdr_trim_idle_frames_ = idle;
}

// XeniaDestiny (VRAM-2): one "XDR: frames" line for the period's swap
// intervals (--xdr_frame_stats_frames), then a new period.
void VulkanCommandProcessor::XdrLogFrameStats() {
  uint64_t n = 0;
  for (uint32_t c : xdr_frame_hist_) {
    n += c;
  }
  if (n && xdr_frame_stats_lines_ < 100) {
    ++xdr_frame_stats_lines_;
    // The upper edge of the bin that holds the q-th interval, in ms.
    auto quantile = [&](uint64_t permille) {
      uint64_t want = (n * permille + 999) / 1000, seen = 0;
      for (uint32_t i = 0; i < kXdrFrameBins; ++i) {
        seen += xdr_frame_hist_[i];
        if (seen >= want) {
          return (i + 1) * 0.5;
        }
      }
      return kXdrFrameBins * 0.5;
    };
    auto at_least = [&](uint32_t ms) {
      uint64_t count = 0;
      for (uint32_t i = ms * 2; i < kXdrFrameBins; ++i) {
        count += xdr_frame_hist_[i];
      }
      return count;
    };
    XELOGI(
        "XDR: frames swaps {}-{}: {} intervals, p50 {} ms, p95 {} ms, p99 {} "
        "ms, max {:.1f} ms; >= 40 ms {}, >= 50 ms {}, >= 100 ms {}",
        xdr_swap_count_ - n + 1, xdr_swap_count_, n, quantile(500),
        quantile(950), quantile(990), xdr_frame_max_us_ / 1000.0,
        at_least(40), at_least(50), at_least(100));
  }
  std::fill(std::begin(xdr_frame_hist_), std::end(xdr_frame_hist_), 0u);
  xdr_frame_max_us_ = 0;
}

// XeniaDestiny: async resolve readback - copy finished ring entries into
// guest memory (the guest CPU then sees what the GPU resolved, a frame or two
// late, as with canary's readback_resolve=fast).
void VulkanCommandProcessor::XdrRbkHarvest() {
  if (xdr_rbk_pending_.empty()) {
    return;
  }
  CheckSubmissionCompletionAndDeviceLoss(0);
  const uint64_t completed = GetCompletedSubmission();
  const ui::vulkan::VulkanDevice* const rb_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& rb_dfn = rb_device->functions();
  bool invalidated = false;
  XdrGpuState& xdr = XdrGpu();
  while (!xdr_rbk_pending_.empty() &&
         xdr_rbk_pending_.front().submission <= completed) {
    const XdrRbkPending pending = xdr_rbk_pending_.front();
    xdr_rbk_pending_.pop_front();
    if (!invalidated) {
      VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
      range.memory = xdr_rbk_ring_memory_;
      range.offset = 0;
      range.size = VK_WHOLE_SIZE;
      rb_dfn.vkInvalidateMappedMemoryRanges(rb_device->device(), 1, &range);
      invalidated = true;
    }
    XdrRbkWriteGuest(pending.guest_address, pending.length,
                     reinterpret_cast<const uint8_t*>(xdr_rbk_ring_mapping_) +
                         pending.ring_offset % kXdrRbkRingSize,
                     pending.scale_x, pending.scale_y, pending.texel_log2,
                     pending.keep_unscaled, pending.average_f32);
    xdr_rbk_ring_tail_ =
        pending.ring_offset + xe::align(pending.copy_length, uint32_t(256));
    ++xdr.resolves_read_back;
    xdr.resolve_bytes_read_back += pending.length;
  }
  if (xdr_rbk_pending_.empty()) {
    xdr_rbk_ring_tail_ = xdr_rbk_ring_head_;
  }
}

// XeniaDestiny: host occlusion queries for Xenos viz queries.
void VulkanCommandProcessor::XdrVizRetire(uint64_t instance_index,
                                          XdrVizInstance& instance) {
  instance.resolved = true;
  instance.visible = instance.fallback || instance.samples != 0;
  xdr_viz_last_visible_[instance.id & 63] = instance.visible ? 1 : 0;
  if (XdrGpu().diag_frames_left) {
    XELOGI("XDR: fd viz resolved id {:02X} inst {} samples {} fallback {}",
           instance.id, instance_index, instance.samples,
           int(instance.fallback));
  }
  if (xdr_viz_current_[instance.id & 63] != instance_index) {
    xdr_viz_instances_.erase(instance_index);
  }
}

void VulkanCommandProcessor::XdrVizHarvest() {
  if (xdr_viz_slots_.empty()) {
    return;
  }
  CheckSubmissionCompletionAndDeviceLoss(0);
  const uint64_t completed = GetCompletedSubmission();
  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  while (!xdr_viz_slots_.empty() &&
         xdr_viz_slots_.front().submission <= completed) {
    const XdrVizSlot slot = xdr_viz_slots_.front();
    uint64_t samples = 1;
    VkResult result = dfn.vkGetQueryPoolResults(
        vulkan_device->device(), xdr_viz_query_pool_,
        uint32_t(xdr_viz_slot_free_ % kXdrVizQuerySlots), 1, sizeof(samples),
        &samples, sizeof(samples), VK_QUERY_RESULT_64_BIT);
    if (result != VK_SUCCESS) {
      // Not available (should not happen after completion): visible.
      samples = 1;
    }
    xdr_viz_slots_.pop_front();
    ++xdr_viz_slot_free_;
    if (slot.report) {
      auto report_it = xdr_zpd_reports_.find(slot.report);
      if (report_it != xdr_zpd_reports_.end()) {
        XdrZpdReport& report = report_it->second;
        report.samples += samples;
        if (report.pending) {
          --report.pending;
        }
        if (report.ended && !report.pending) {
          uint64_t count = report.fallback
                               ? uint64_t(std::max(
                                     cvars::query_occlusion_fake_sample_count,
                                     0))
                               : XdrZpdGuestSamples(report.samples);
          XdrZpdWrite(report.end_address, count);
          if (xdr_zpd_awaiting_) {
            --xdr_zpd_awaiting_;
          }
          if (XdrGpu().diag_frames_left) {
            XELOGI("XDR: fd zpd resolved {:08X} samples {}",
                   report.end_address, report.samples);
          }
          xdr_zpd_reports_.erase(report_it);
        }
      }
    }
    if (!slot.instance) {
      continue;
    }
    auto it = xdr_viz_instances_.find(slot.instance);
    if (it == xdr_viz_instances_.end()) {
      continue;
    }
    XdrVizInstance& instance = it->second;
    instance.samples += samples;
    if (instance.pending) {
      --instance.pending;
    }
    if (!instance.active && !instance.pending && !instance.resolved) {
      XdrVizRetire(slot.instance, instance);
    }
  }
}

// XeniaDestiny: with draw resolution scaling, every guest pixel is
// scale_x * scale_y host pixels, so host occlusion counts are that many times
// the guest's. Rounded up, so a draw with any visible host sample stays visible.
uint64_t VulkanCommandProcessor::XdrZpdGuestSamples(
    uint64_t host_samples) const {
  uint64_t scale_area = uint64_t(texture_cache_->draw_resolution_scale_x()) *
                        texture_cache_->draw_resolution_scale_y();
  if (scale_area <= 1) {
    return host_samples;
  }
  return (host_samples + scale_area - 1) / scale_area;
}

void VulkanCommandProcessor::XdrZpdWrite(uint32_t address, uint64_t count) {
  auto* counts = memory_->TranslatePhysical<xenos::xe_gpu_depth_sample_counts*>(
      address);
  std::memset(counts, 0, sizeof(xenos::xe_gpu_depth_sample_counts));
  uint32_t count32 = uint32_t(std::min(count, uint64_t(0x7FFFFFFF)));
  counts->ZPass_A = count32;
  counts->Total_A = count32;
}

bool VulkanCommandProcessor::XdrZpdEvent(uint32_t address, bool is_end) {
  if (xdr_viz_query_pool_ == VK_NULL_HANDLE) {
    return false;
  }
  XdrVizHarvest();
  if (!is_end) {
    // Begin: the counters are the zero base, as the fake path writes them.
    XdrZpdWrite(address, 0);
    uint64_t report_index = xdr_zpd_next_report_++;
    xdr_zpd_reports_[report_index] = XdrZpdReport();
    xdr_zpd_current_ = report_index;
    // Bound the map if the guest never ends reports.
    if (xdr_zpd_reports_.size() > 4 * kXdrVizQuerySlots) {
      xdr_zpd_reports_.clear();
      xdr_zpd_awaiting_ = 0;
      xdr_zpd_reports_[report_index] = XdrZpdReport();
    }
    return true;
  }
  auto report_it = xdr_zpd_reports_.find(xdr_zpd_current_);
  xdr_zpd_current_ = 0;
  if (report_it == xdr_zpd_reports_.end()) {
    // End without a begin seen: as the fake path.
    return false;
  }
  XdrZpdReport& report = report_it->second;
  report.ended = true;
  report.end_address = address;
  if (!report.pending) {
    // Every measured draw is in (or none was drawn): the result is known now.
    uint64_t count =
        report.fallback
            ? uint64_t(std::max(cvars::query_occlusion_fake_sample_count, 0))
            : XdrZpdGuestSamples(report.samples);
    XdrZpdWrite(address, count);
    xdr_zpd_reports_.erase(report_it);
    return true;
  }
  ++xdr_zpd_awaiting_;
  if (XdrGpu().zpd_host >= 2) {
    // Exact: wait for the GPU now (XdrVizHarvest writes the result).
    AwaitAllQueueOperationsCompletion();
    XdrVizHarvest();
  }
  // Otherwise the guest's end structure keeps D3D's "pending" sentinel until
  // XdrVizHarvest writes the real count, as the console's GPU writes it
  // asynchronously.
  return true;
}

void VulkanCommandProcessor::XdrIdlePoll() {
  if (xdr_zpd_awaiting_ && submission_open_ && !xdr_viz_slots_.empty() &&
      xdr_viz_slots_.back().submission >= GetCurrentSubmission()) {
    // The guest may be waiting for a report recorded in the open submission:
    // submit it so the result can arrive.
    EndSubmission(false);
  }
  XdrVizHarvest();
  XdrRbkHarvest();
}

void VulkanCommandProcessor::PrepareForWait() {
  CommandProcessor::PrepareForWait();
  XdrIdlePoll();  // XeniaDestiny
}

void VulkanCommandProcessor::XdrVizBegin(uint32_t id) {
  id &= 63;
  // The previous instance of this ID, if still waiting for slots, stays in
  // the map until its slots are harvested.
  uint64_t previous = xdr_viz_current_[id];
  auto previous_it = xdr_viz_instances_.find(previous);
  if (previous_it != xdr_viz_instances_.end() &&
      (previous_it->second.resolved || !previous_it->second.pending)) {
    xdr_viz_instances_.erase(previous_it);
  }
  uint64_t instance_index = xdr_viz_next_instance_++;
  XdrVizInstance& instance = xdr_viz_instances_[instance_index];
  instance.id = id;
  xdr_viz_current_[id] = instance_index;
  // Bound the map if the guest never ends queries.
  if (xdr_viz_instances_.size() > 4 * kXdrVizQuerySlots) {
    xdr_viz_instances_.clear();
    xdr_viz_instances_[instance_index].id = id;
  }
}

void VulkanCommandProcessor::XdrVizEnd(uint32_t id) {
  id &= 63;
  auto it = xdr_viz_instances_.find(xdr_viz_current_[id]);
  if (it == xdr_viz_instances_.end()) {
    return;
  }
  XdrVizInstance& instance = it->second;
  instance.active = false;
  if (!instance.pending && !instance.resolved) {
    // No measured survey draw (none issued, or none reached the host): a real
    // "not visible" unless a survey could not be measured (fallback).
    XdrVizRetire(it->first, instance);
  }
}

bool VulkanCommandProcessor::XdrVizPredicate(uint32_t id) {
  id &= 63;
  auto it = xdr_viz_instances_.find(xdr_viz_current_[id]);
  if (it == xdr_viz_instances_.end()) {
    // No survey with this ID yet: as upstream.
    return true;
  }
  if (!it->second.resolved) {
    XdrVizHarvest();
    it = xdr_viz_instances_.find(xdr_viz_current_[id]);
    if (it == xdr_viz_instances_.end()) {
      return true;
    }
  }
  XdrVizInstance& instance = it->second;
  if (instance.resolved) {
    return instance.visible;
  }
  if (instance.fallback || instance.active) {
    return true;
  }
  if (XdrGpu().viz_mode >= 3) {
    // Exact: submit and wait for this instance's slots.
    uint64_t instance_index = it->first;
    AwaitAllQueueOperationsCompletion();
    XdrVizHarvest();
    it = xdr_viz_instances_.find(instance_index);
    if (it != xdr_viz_instances_.end() && it->second.resolved) {
      return it->second.visible;
    }
    return true;
  }
  // Latent: the last resolved answer for this ID (normally the previous
  // frame's), else visible.
  int8_t last = xdr_viz_last_visible_[id];
  return last != 0;
}

void VulkanCommandProcessor::InitializeTrace() {
  CommandProcessor::InitializeTrace();

  if (!BeginSubmission(true)) {
    return;
  }
  // TODO(Triang3l): Write the EDRAM.
  bool shared_memory_submitted =
      shared_memory_->InitializeTraceSubmitDownloads();
  if (!shared_memory_submitted) {
    return;
  }
  AwaitAllQueueOperationsCompletion();
  if (shared_memory_submitted) {
    shared_memory_->InitializeTraceCompleteDownloads();
  }
}

void VulkanCommandProcessor::CheckSubmissionCompletionAndDeviceLoss(
    uint64_t await_submission) {
  // Only report once, no need to retry a wait that won't succeed anyway.
  if (device_lost_) {
    return;
  }

  if (await_submission >= GetCurrentSubmission()) {
    if (submission_open_) {
      EndSubmission(false);
    }
    // A submission won't be ended if it hasn't been started, or if ending
    // has failed - clamp the index.
    await_submission = GetCurrentSubmission() - 1;
  }

  completion_timeline_.AwaitSubmissionAndUpdateCompleted(await_submission);

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();

  if (vulkan_device->IsLost()) {
    device_lost_ = true;
    graphics_system_->OnHostGpuLossFromAnyThread(true);
    return;
  }

  const uint64_t completed_submission = GetCompletedSubmission();

  // Reclaim semaphores.
  while (!submissions_in_flight_semaphores_.empty()) {
    const auto& semaphore_submission =
        submissions_in_flight_semaphores_.front();
    if (semaphore_submission.first > completed_submission) {
      break;
    }
    semaphores_free_.push_back(semaphore_submission.second);
    submissions_in_flight_semaphores_.pop_front();
  }

  // Reclaim command pools.
  while (!command_buffers_submitted_.empty()) {
    const auto& command_buffer_pair = command_buffers_submitted_.front();
    if (command_buffer_pair.first > completed_submission) {
      break;
    }
    command_buffers_writable_.push_back(command_buffer_pair.second);
    command_buffers_submitted_.pop_front();
  }

  shared_memory_->CompletedSubmissionUpdated();

  primitive_processor_->CompletedSubmissionUpdated();

  render_target_cache_->CompletedSubmissionUpdated();

  texture_cache_->CompletedSubmissionUpdated(completed_submission);

  // Destroy objects scheduled for destruction.
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  while (!destroy_framebuffers_.empty()) {
    const auto& destroy_pair = destroy_framebuffers_.front();
    if (destroy_pair.first > completed_submission) {
      break;
    }
    dfn.vkDestroyFramebuffer(device, destroy_pair.second, nullptr);
    destroy_framebuffers_.pop_front();
  }
  while (!destroy_buffers_.empty()) {
    const auto& destroy_pair = destroy_buffers_.front();
    if (destroy_pair.first > completed_submission) {
      break;
    }
    dfn.vkDestroyBuffer(device, destroy_pair.second, nullptr);
    destroy_buffers_.pop_front();
  }
  while (!destroy_memory_.empty()) {
    const auto& destroy_pair = destroy_memory_.front();
    if (destroy_pair.first > completed_submission) {
      break;
    }
    dfn.vkFreeMemory(device, destroy_pair.second, nullptr);
    destroy_memory_.pop_front();
  }
}

bool VulkanCommandProcessor::BeginSubmission(bool is_guest_command) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  if (device_lost_) {
    return false;
  }

  bool is_opening_frame = is_guest_command && !frame_open_;
  if (submission_open_ && !is_opening_frame) {
    return true;
  }

  // XeniaDestiny (SC-B): shader intake, pipeline hints, counters (once per submission).
  ++XdrFrame().submissions;
  if (pipeline_cache_) {
    pipeline_cache_->XdrPump();
  }

  // Check the fence - needed for all kinds of submissions (to reclaim transient
  // resources early) and specifically for frames (not to queue too many), and
  // await the availability of the current frame. Also check whether the device
  // is still available, and whether the await was successful.
  uint64_t await_submission =
      is_opening_frame
          ? closed_frame_submissions_[frame_current_ % kMaxFramesInFlight]
          : 0;
  CheckSubmissionCompletionAndDeviceLoss(await_submission);
  const uint64_t completed_submission = GetCompletedSubmission();
  if (device_lost_ || completed_submission < await_submission) {
    return false;
  }

  if (is_opening_frame) {
    // Update the completed frame index, also obtaining the actual completed
    // frame number (since the CPU may be actually less than 3 frames behind)
    // before reclaiming resources tracked with the frame number.
    frame_completed_ = std::max(frame_current_, uint64_t(kMaxFramesInFlight)) -
                       kMaxFramesInFlight;
    for (uint64_t frame = frame_completed_ + 1; frame < frame_current_;
         ++frame) {
      if (closed_frame_submissions_[frame % kMaxFramesInFlight] >
          completed_submission) {
        break;
      }
      frame_completed_ = frame;
    }
  }

  if (!submission_open_) {
    submission_open_ = true;

    // Start a new deferred command buffer - will submit it to the real one in
    // the end of the submission (when async pipeline object creation requests
    // are fulfilled).
    // XeniaDestiny (DP-2): or record it on the replay thread meanwhile.
    bool xdr_stream = cvars::xdr_replay_thread;
    deferred_command_buffer_.Reset(xdr_stream);
    if (xdr_stream) {
      XdrStreamBeginSubmission();
    }

    // Reset cached state of the command buffer.
    dynamic_viewport_update_needed_ = true;
    dynamic_scissor_update_needed_ = true;
    dynamic_depth_bias_update_needed_ = true;
    dynamic_blend_constants_update_needed_ = true;
    dynamic_stencil_compare_mask_front_update_needed_ = true;
    dynamic_stencil_compare_mask_back_update_needed_ = true;
    dynamic_stencil_write_mask_front_update_needed_ = true;
    dynamic_stencil_write_mask_back_update_needed_ = true;
    dynamic_stencil_reference_front_update_needed_ = true;
    dynamic_stencil_reference_back_update_needed_ = true;
    current_render_pass_ = VK_NULL_HANDLE;
    current_framebuffer_ = nullptr;
    current_guest_graphics_pipeline_ = nullptr;
    current_external_graphics_pipeline_ = VK_NULL_HANDLE;
    current_external_compute_pipeline_ = VK_NULL_HANDLE;
    current_guest_graphics_pipeline_layout_ = nullptr;
    current_graphics_descriptor_sets_bound_up_to_date_ = 0;

    primitive_processor_->BeginSubmission();

    texture_cache_->BeginSubmission(GetCurrentSubmission());
  }

  if (is_opening_frame) {
    frame_open_ = true;

    // Reset bindings that depend on transient data.
    std::memset(current_float_constant_map_vertex_, 0,
                sizeof(current_float_constant_map_vertex_));
    std::memset(current_float_constant_map_pixel_, 0,
                sizeof(current_float_constant_map_pixel_));
    std::memset(current_graphics_descriptor_sets_, 0,
                sizeof(current_graphics_descriptor_sets_));
    current_constant_buffers_up_to_date_ = 0;
    current_graphics_descriptor_sets_
        [SpirvShaderTranslator::kDescriptorSetSharedMemoryAndEdram] =
            shared_memory_and_edram_descriptor_set_;
    current_graphics_descriptor_set_values_up_to_date_ =
        UINT32_C(1)
        << SpirvShaderTranslator::kDescriptorSetSharedMemoryAndEdram;

    // Reclaim pool pages - no need to do this every small submission since some
    // may be reused.
    // FIXME(Triang3l): This will result in a memory leak if the guest is not
    // presenting.
    uniform_buffer_pool_->Reclaim(frame_completed_);
    while (!single_transient_descriptors_used_.empty()) {
      const UsedSingleTransientDescriptor& used_transient_descriptor =
          single_transient_descriptors_used_.front();
      if (used_transient_descriptor.frame > frame_completed_) {
        break;
      }
      single_transient_descriptors_free_[size_t(
                                             used_transient_descriptor.layout)]
          .push_back(used_transient_descriptor.set);
      single_transient_descriptors_used_.pop_front();
    }
    while (!constants_transient_descriptors_used_.empty()) {
      const std::pair<uint64_t, VkDescriptorSet>& used_transient_descriptor =
          constants_transient_descriptors_used_.front();
      if (used_transient_descriptor.first > frame_completed_) {
        break;
      }
      constants_transient_descriptors_free_.push_back(
          used_transient_descriptor.second);
      constants_transient_descriptors_used_.pop_front();
    }
    while (!texture_transient_descriptor_sets_used_.empty()) {
      const UsedTextureTransientDescriptorSet& used_transient_descriptor_set =
          texture_transient_descriptor_sets_used_.front();
      if (used_transient_descriptor_set.frame > frame_completed_) {
        break;
      }
      auto it = texture_transient_descriptor_sets_free_.find(
          used_transient_descriptor_set.layout);
      if (it == texture_transient_descriptor_sets_free_.end()) {
        it =
            texture_transient_descriptor_sets_free_
                .emplace(
                    std::piecewise_construct,
                    std::forward_as_tuple(used_transient_descriptor_set.layout),
                    std::forward_as_tuple())
                .first;
      }
      it->second.push_back(used_transient_descriptor_set.set);
      texture_transient_descriptor_sets_used_.pop_front();
    }

    primitive_processor_->BeginFrame();

    texture_cache_->BeginFrame();
  }

  return true;
}

// XeniaDestiny (DP-2): a writable command buffer, reset and begun on this
// thread, handed to the replay thread for this submission. On failure the
// stored commands are executed at the end of the submission as usual.
bool VulkanCommandProcessor::XdrStreamBeginSubmission() {
  ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  CommandBuffer command_buffer;
  if (!command_buffers_writable_.empty()) {
    command_buffer = command_buffers_writable_.back();
  } else {
    VkCommandPoolCreateInfo command_pool_create_info = {
        VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    command_pool_create_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    command_pool_create_info.queueFamilyIndex =
        vulkan_device->queue_family_graphics_compute();
    if (dfn.vkCreateCommandPool(device, &command_pool_create_info, nullptr,
                                &command_buffer.pool) != VK_SUCCESS) {
      return false;
    }
    VkCommandBufferAllocateInfo command_buffer_allocate_info = {
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    command_buffer_allocate_info.commandPool = command_buffer.pool;
    command_buffer_allocate_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    command_buffer_allocate_info.commandBufferCount = 1;
    if (dfn.vkAllocateCommandBuffers(device, &command_buffer_allocate_info,
                                     &command_buffer.buffer) != VK_SUCCESS) {
      dfn.vkDestroyCommandPool(device, command_buffer.pool, nullptr);
      return false;
    }
    command_buffers_writable_.push_back(command_buffer);
  }
  if (dfn.vkResetCommandPool(device, command_buffer.pool, 0) != VK_SUCCESS) {
    return false;
  }
  VkCommandBufferBeginInfo command_buffer_begin_info = {
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  command_buffer_begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (dfn.vkBeginCommandBuffer(command_buffer.buffer,
                               &command_buffer_begin_info) != VK_SUCCESS) {
    return false;
  }
  command_buffers_writable_.pop_back();
  xdr_stream_command_buffer_ = command_buffer;
  deferred_command_buffer_.XdrStreamBegin(command_buffer.buffer);
  return true;
}

bool VulkanCommandProcessor::EndSubmission(bool is_swap) {
  ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // Make sure everything needed for submitting exist.
  if (submission_open_) {
    if (!sparse_memory_binds_.empty() && semaphores_free_.empty()) {
      VkSemaphoreCreateInfo semaphore_create_info;
      semaphore_create_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
      semaphore_create_info.pNext = nullptr;
      semaphore_create_info.flags = 0;
      VkSemaphore semaphore;
      if (dfn.vkCreateSemaphore(device, &semaphore_create_info, nullptr,
                                &semaphore) != VK_SUCCESS) {
        XELOGE("Failed to create a Vulkan semaphore");
        return false;
      }
      semaphores_free_.push_back(semaphore);
    }
    if (!deferred_command_buffer_.xdr_streaming() &&  // XeniaDestiny (DP-2)
        command_buffers_writable_.empty()) {
      CommandBuffer command_buffer;
      VkCommandPoolCreateInfo command_pool_create_info;
      command_pool_create_info.sType =
          VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
      command_pool_create_info.pNext = nullptr;
      command_pool_create_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
      command_pool_create_info.queueFamilyIndex =
          vulkan_device->queue_family_graphics_compute();
      if (dfn.vkCreateCommandPool(device, &command_pool_create_info, nullptr,
                                  &command_buffer.pool) != VK_SUCCESS) {
        XELOGE("Failed to create a Vulkan command pool");
        return false;
      }
      VkCommandBufferAllocateInfo command_buffer_allocate_info;
      command_buffer_allocate_info.sType =
          VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
      command_buffer_allocate_info.pNext = nullptr;
      command_buffer_allocate_info.commandPool = command_buffer.pool;
      command_buffer_allocate_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      command_buffer_allocate_info.commandBufferCount = 1;
      if (dfn.vkAllocateCommandBuffers(device, &command_buffer_allocate_info,
                                       &command_buffer.buffer) != VK_SUCCESS) {
        XELOGE("Failed to allocate a Vulkan command buffer");
        dfn.vkDestroyCommandPool(device, command_buffer.pool, nullptr);
        return false;
      }
      command_buffers_writable_.push_back(command_buffer);
    }
  }

  bool is_closing_frame = is_swap && frame_open_;

  if (is_closing_frame) {
    primitive_processor_->EndFrame();
  }

  if (submission_open_) {
    assert_false(scratch_buffer_used_);

    EndRenderPass();

    render_target_cache_->EndSubmission();

    // XeniaDestiny: flush the shader / pipeline storage files written to.
    pipeline_cache_->EndSubmission();

    primitive_processor_->EndSubmission();

    shared_memory_->EndSubmission();

    uniform_buffer_pool_->FlushWrites();

    // XeniaDestiny (VRAM-1): the idle scaled resolve heaps' unbinds go with
    // this submission's sparse binds.
    if (is_closing_frame && xdr_trim_idle_frames_) {
      xdr_trim_heaps_ =
          texture_cache_->XdrReleaseIdleScaledResolveHeaps(xdr_trim_idle_frames_);
      if (xdr_trim_heaps_ && semaphores_free_.empty()) {
        VkSemaphoreCreateInfo semaphore_create_info = {
            VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore semaphore;
        if (dfn.vkCreateSemaphore(device, &semaphore_create_info, nullptr,
                                  &semaphore) != VK_SUCCESS) {
          XELOGE("Failed to create a Vulkan semaphore");
          return false;
        }
        semaphores_free_.push_back(semaphore);
      }
    }

    // Submit sparse binds earlier, before executing the deferred command
    // buffer, to reduce latency.
    if (!sparse_memory_binds_.empty()) {
      sparse_buffer_bind_infos_temp_.clear();
      sparse_buffer_bind_infos_temp_.reserve(sparse_buffer_binds_.size());
      for (const SparseBufferBind& sparse_buffer_bind : sparse_buffer_binds_) {
        VkSparseBufferMemoryBindInfo& sparse_buffer_bind_info =
            sparse_buffer_bind_infos_temp_.emplace_back();
        sparse_buffer_bind_info.buffer = sparse_buffer_bind.buffer;
        sparse_buffer_bind_info.bindCount = sparse_buffer_bind.bind_count;
        sparse_buffer_bind_info.pBinds =
            sparse_memory_binds_.data() + sparse_buffer_bind.bind_offset;
      }
      assert_false(semaphores_free_.empty());
      VkSemaphore bind_sparse_semaphore = semaphores_free_.back();
      VkBindSparseInfo bind_sparse_info;
      bind_sparse_info.sType = VK_STRUCTURE_TYPE_BIND_SPARSE_INFO;
      bind_sparse_info.pNext = nullptr;
      bind_sparse_info.waitSemaphoreCount = 0;
      bind_sparse_info.pWaitSemaphores = nullptr;
      bind_sparse_info.bufferBindCount =
          uint32_t(sparse_buffer_bind_infos_temp_.size());
      bind_sparse_info.pBufferBinds =
          !sparse_buffer_bind_infos_temp_.empty()
              ? sparse_buffer_bind_infos_temp_.data()
              : nullptr;
      bind_sparse_info.imageOpaqueBindCount = 0;
      bind_sparse_info.pImageOpaqueBinds = nullptr;
      bind_sparse_info.imageBindCount = 0;
      bind_sparse_info.pImageBinds = 0;
      bind_sparse_info.signalSemaphoreCount = 1;
      bind_sparse_info.pSignalSemaphores = &bind_sparse_semaphore;
      VkResult bind_sparse_result;
      {
        ui::vulkan::VulkanDevice::Queue::Acquisition queue_acquisition =
            vulkan_device->AcquireQueue(
                vulkan_device->queue_family_sparse_binding(), 0);
        bind_sparse_result = dfn.vkQueueBindSparse(
            queue_acquisition.queue(), 1, &bind_sparse_info, VK_NULL_HANDLE);
      }
      if (bind_sparse_result != VK_SUCCESS) {
        XELOGE("Failed to submit Vulkan sparse binds");
        return false;
      }
      current_submission_wait_semaphores_.push_back(bind_sparse_semaphore);
      semaphores_free_.pop_back();
      current_submission_wait_stage_masks_.push_back(
          sparse_bind_wait_stage_mask_);
      sparse_bind_wait_stage_mask_ = 0;
      sparse_buffer_binds_.clear();
      sparse_memory_binds_.clear();
    }

    SubmitBarriers(true);

    // XeniaDestiny (DP-2): the replay thread has recorded the commands so far;
    // wait for the rest. The viz query reset goes into a prologue command
    // buffer submitted first.
    uint64_t xdr_replay_start =
        xdr_replay_stats_every_ ? Clock::QueryHostTickCount() : 0;
    const bool xdr_streamed = deferred_command_buffer_.xdr_streaming();
    CommandBuffer command_buffer;
    VkCommandBuffer xdr_submit_buffers[2];
    uint32_t xdr_submit_buffer_count = 1;
    if (xdr_streamed) {
      DeferredCommandBuffer::XdrStreamResult xdr_result =
          deferred_command_buffer_.XdrStreamFinish();
      command_buffer = xdr_stream_command_buffer_;
      bool xdr_ok = true;
      if (xdr_viz_query_pool_ != VK_NULL_HANDLE &&
          xdr_viz_slot_reset_ < xdr_viz_slot_alloc_) {
        if (command_buffer.xdr_prologue == VK_NULL_HANDLE) {
          VkCommandBufferAllocateInfo prologue_allocate_info = {
              VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
          prologue_allocate_info.commandPool = command_buffer.pool;
          prologue_allocate_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
          prologue_allocate_info.commandBufferCount = 1;
          if (dfn.vkAllocateCommandBuffers(device, &prologue_allocate_info,
                                           &command_buffer.xdr_prologue) !=
              VK_SUCCESS) {
            command_buffer.xdr_prologue = VK_NULL_HANDLE;
          }
        }
        VkCommandBufferBeginInfo prologue_begin_info = {
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        prologue_begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        xdr_ok = command_buffer.xdr_prologue != VK_NULL_HANDLE &&
                 dfn.vkBeginCommandBuffer(command_buffer.xdr_prologue,
                                          &prologue_begin_info) == VK_SUCCESS;
        if (xdr_ok) {
          uint32_t first = uint32_t(xdr_viz_slot_reset_ % kXdrVizQuerySlots);
          uint32_t count = uint32_t(xdr_viz_slot_alloc_ - xdr_viz_slot_reset_);
          uint32_t first_part = std::min(count, kXdrVizQuerySlots - first);
          dfn.vkCmdResetQueryPool(command_buffer.xdr_prologue,
                                  xdr_viz_query_pool_, first, first_part);
          if (count > first_part) {
            dfn.vkCmdResetQueryPool(command_buffer.xdr_prologue,
                                    xdr_viz_query_pool_, 0, count - first_part);
          }
          xdr_ok = dfn.vkEndCommandBuffer(command_buffer.xdr_prologue) ==
                   VK_SUCCESS;
        }
        if (xdr_ok) {
          xdr_submit_buffers[0] = command_buffer.xdr_prologue;
          xdr_submit_buffer_count = 2;
        }
      }
      xdr_submit_buffers[xdr_submit_buffer_count - 1] = command_buffer.buffer;
      if (xdr_ok &&
          dfn.vkEndCommandBuffer(command_buffer.buffer) != VK_SUCCESS) {
        xdr_ok = false;
      }
      if (!xdr_ok) {
        // Retried by the next EndSubmission on this thread (Execute of the
        // stored commands into this pool, reset).
        XELOGE("XDR: replay: failed to finish the streamed command buffer");
        command_buffers_writable_.push_back(command_buffer);
        return false;
      }
      if (xdr_submit_buffer_count == 2) {
        xdr_viz_slot_reset_ = xdr_viz_slot_alloc_;
      }
      if (xdr_replay_stats_every_) {
        ++xdr_replay_stats_.streamed;
        xdr_replay_stats_.parked += uint64_t(xdr_result.parked);
        xdr_replay_stats_.worker_ticks += xdr_result.worker_ticks;
        xdr_replay_stats_.grace_ticks += xdr_result.grace_ticks;
        xdr_replay_stats_.elements += xdr_result.elements;
      }
    } else {
      assert_false(command_buffers_writable_.empty());
      command_buffer = command_buffers_writable_.back();
      if (dfn.vkResetCommandPool(device, command_buffer.pool, 0) != VK_SUCCESS) {
        XELOGE("Failed to reset a Vulkan command pool");
        return false;
      }
      VkCommandBufferBeginInfo command_buffer_begin_info;
      command_buffer_begin_info.sType =
          VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
      command_buffer_begin_info.pNext = nullptr;
      command_buffer_begin_info.flags =
          VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      command_buffer_begin_info.pInheritanceInfo = nullptr;
      if (dfn.vkBeginCommandBuffer(command_buffer.buffer,
                                   &command_buffer_begin_info) != VK_SUCCESS) {
        XELOGE("Failed to begin a Vulkan command buffer");
        return false;
      }
      // XeniaDestiny: reset the viz query slots this submission uses, before
      // its commands (outside any render pass).
      if (xdr_viz_query_pool_ != VK_NULL_HANDLE &&
          xdr_viz_slot_reset_ < xdr_viz_slot_alloc_) {
        uint32_t first = uint32_t(xdr_viz_slot_reset_ % kXdrVizQuerySlots);
        uint32_t count = uint32_t(xdr_viz_slot_alloc_ - xdr_viz_slot_reset_);
        uint32_t first_part = std::min(count, kXdrVizQuerySlots - first);
        dfn.vkCmdResetQueryPool(command_buffer.buffer, xdr_viz_query_pool_,
                                first, first_part);
        if (count > first_part) {
          dfn.vkCmdResetQueryPool(command_buffer.buffer, xdr_viz_query_pool_, 0,
                                  count - first_part);
        }
        xdr_viz_slot_reset_ = xdr_viz_slot_alloc_;
      }
      deferred_command_buffer_.Execute(command_buffer.buffer);
      if (dfn.vkEndCommandBuffer(command_buffer.buffer) != VK_SUCCESS) {
        XELOGE("Failed to end a Vulkan command buffer");
        return false;
      }
      xdr_submit_buffers[0] = command_buffer.buffer;
    }  // XeniaDestiny (DP-2): !xdr_streamed
    if (xdr_replay_stats_every_) {
      ++xdr_replay_stats_.submissions;
      xdr_replay_stats_.cp_ticks +=
          Clock::QueryHostTickCount() - xdr_replay_start;
    }

    const uint64_t submission_index = GetCurrentSubmission();

    VkSubmitInfo submit_info = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    if (!current_submission_wait_semaphores_.empty()) {
      submit_info.waitSemaphoreCount =
          uint32_t(current_submission_wait_semaphores_.size());
      submit_info.pWaitSemaphores = current_submission_wait_semaphores_.data();
      submit_info.pWaitDstStageMask =
          current_submission_wait_stage_masks_.data();
    }
    submit_info.commandBufferCount = xdr_submit_buffer_count;
    submit_info.pCommandBuffers = xdr_submit_buffers;
    const VkResult submit_result = completion_timeline_.AcquireFenceAndSubmit(
        vulkan_device->queue_family_graphics_compute(), 0, 1, &submit_info);
    if (submit_result != VK_SUCCESS) {
      XELOGE("Failed to submit a GPU emulation Vulkan command buffer: {}",
             vk::to_string(vk::Result(submit_result)));
      if (vulkan_device->IsLost() && !device_lost_) {
        device_lost_ = true;
        graphics_system_->OnHostGpuLossFromAnyThread(true);
      }
      if (xdr_streamed) {
        command_buffers_writable_.push_back(command_buffer);  // DP-2
      }
      return false;
    }
    current_submission_wait_stage_masks_.clear();
    for (VkSemaphore semaphore : current_submission_wait_semaphores_) {
      submissions_in_flight_semaphores_.emplace_back(submission_index,
                                                     semaphore);
    }
    current_submission_wait_semaphores_.clear();
    command_buffers_submitted_.emplace_back(submission_index, command_buffer);
    if (!xdr_streamed) {  // XeniaDestiny (DP-2): taken out at the beginning
      command_buffers_writable_.pop_back();
    }

    submission_open_ = false;
  }

  if (is_closing_frame) {
    frame_open_ = false;
    // Submission already closed now, so minus 1.
    closed_frame_submissions_[(frame_current_++) % kMaxFramesInFlight] =
        GetCurrentSubmission() - 1;

    // XeniaDestiny (DP-2): replay cost on this thread vs the replay thread.
    if (xdr_replay_stats_every_ &&
        ++xdr_replay_stats_.frames >= xdr_replay_stats_every_) {
      const XdrReplayStats& rs = xdr_replay_stats_;
      double ms_per_frame =
          1000.0 / double(Clock::QueryHostTickFrequency()) / double(rs.frames);
      XELOGI(
          "XDR: replay {} frames: streamed {}/{} submissions (parked {}), "
          "this thread {:.2f} ms/frame, replay thread {:.2f} ms/frame (late "
          "pipeline waits {:.2f}), {} KB/frame, replay_thread {}",
          rs.frames, rs.streamed, rs.submissions, rs.parked,
          double(rs.cp_ticks) * ms_per_frame,
          double(rs.worker_ticks) * ms_per_frame,
          double(rs.grace_ticks) * ms_per_frame,
          rs.elements * sizeof(uintmax_t) / 1024 / rs.frames,
          int(cvars::xdr_replay_thread));
      xdr_replay_stats_ = {};
    }

    // XeniaDestiny (VRAM-1): the idle host render targets, destroyed once
    // the GPU is done with them (no wait).
    if (xdr_trim_idle_frames_ && !cache_clear_requested_) {
      uint64_t trim_t0 = Clock::QueryHostTickCount();
      uint64_t rt_bytes = 0;
      size_t rt_count = render_target_cache_->XdrPruneIdleRenderTargets(
          xdr_trim_idle_frames_, rt_bytes);
      xdr_trim_rt_total_ += rt_count;
      xdr_trim_rt_bytes_total_ += rt_bytes;
      if ((rt_count || xdr_trim_heaps_) && xdr_trim_lines_ < 500) {
        ++xdr_trim_lines_;
        XELOGI(
            "XDR: vram trim swap {} ({}, idle {} frames): render targets {} "
            "({} MB) -> {} left ({} MB), scaled resolve heaps {} ({} MB) -> {} "
            "MB, {} us",
            xdr_swap_count_, xdr_trim_why_, xdr_trim_idle_frames_, rt_count,
            rt_bytes >> 20, XdrVram().render_target_count - rt_count,
            (XdrVram().render_target_bytes - rt_bytes) >> 20, xdr_trim_heaps_,
            (uint64_t(xdr_trim_heaps_) *
             VulkanTextureCache::kScaledResolveHeapSize) >>
                20,
            texture_cache_->XdrScaledResolveCommittedBytes() >> 20,
            (Clock::QueryHostTickCount() - trim_t0) * 1000000 /
                Clock::QueryHostTickFrequency());
      }
    }
    xdr_trim_idle_frames_ = 0;
    xdr_trim_heaps_ = 0;
    if (cache_clear_requested_ && AwaitAllQueueOperationsCompletion()) {
      cache_clear_requested_ = false;

      DestroyScratchBuffer();

      for (SwapFramebuffer& swap_framebuffer : swap_framebuffers_) {
        ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyFramebuffer, device,
                                               swap_framebuffer.framebuffer);
      }

      assert_true(command_buffers_submitted_.empty());
      for (const CommandBuffer& command_buffer : command_buffers_writable_) {
        dfn.vkDestroyCommandPool(device, command_buffer.pool, nullptr);
      }
      command_buffers_writable_.clear();

      ClearTransientDescriptorPools();

      uniform_buffer_pool_->ClearCache();

      texture_cache_->ClearCache();

      render_target_cache_->ClearCache();

      // Not clearing the pipeline layouts and the descriptor set layouts as
      // they're referenced by pipelines, which are not destroyed.

      primitive_processor_->ClearCache();

      shared_memory_->ClearCache();
    }
  }

  return true;
}

void VulkanCommandProcessor::ClearTransientDescriptorPools() {
  texture_transient_descriptor_sets_free_.clear();
  texture_transient_descriptor_sets_used_.clear();
  transient_descriptor_allocator_textures_.Reset();

  constants_transient_descriptors_free_.clear();
  constants_transient_descriptors_used_.clear();
  for (std::vector<VkDescriptorSet>& transient_descriptors_free :
       single_transient_descriptors_free_) {
    transient_descriptors_free.clear();
  }
  single_transient_descriptors_used_.clear();
  transient_descriptor_allocator_storage_buffer_.Reset();
  transient_descriptor_allocator_uniform_buffer_.Reset();
}

void VulkanCommandProcessor::SplitPendingBarrier() {
  size_t pending_buffer_memory_barrier_count =
      pending_barriers_buffer_memory_barriers_.size();
  size_t pending_image_memory_barrier_count =
      pending_barriers_image_memory_barriers_.size();
  if (!current_pending_barrier_.src_stage_mask &&
      !current_pending_barrier_.dst_stage_mask &&
      current_pending_barrier_.buffer_memory_barriers_offset >=
          pending_buffer_memory_barrier_count &&
      current_pending_barrier_.image_memory_barriers_offset >=
          pending_image_memory_barrier_count) {
    return;
  }
  pending_barriers_.emplace_back(current_pending_barrier_);
  current_pending_barrier_.src_stage_mask = 0;
  current_pending_barrier_.dst_stage_mask = 0;
  current_pending_barrier_.buffer_memory_barriers_offset =
      pending_buffer_memory_barrier_count;
  current_pending_barrier_.image_memory_barriers_offset =
      pending_image_memory_barrier_count;
}

void VulkanCommandProcessor::DestroyScratchBuffer() {
  assert_false(scratch_buffer_used_);

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  scratch_buffer_last_usage_submission_ = 0;
  scratch_buffer_last_access_mask_ = 0;
  scratch_buffer_last_stage_mask_ = 0;
  scratch_buffer_size_ = 0;
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device,
                                         scratch_buffer_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device,
                                         scratch_buffer_memory_);
}

void VulkanCommandProcessor::UpdateDynamicState(
    const draw_util::ViewportInfo& viewport_info, bool primitive_polygonal,
    reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t draw_resolution_scale_x, uint32_t draw_resolution_scale_y) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  const RegisterFile& regs = *register_file_;

  // Window parameters.
  // http://ftp.tku.edu.tw/NetBSD/NetBSD-current/xsrc/external/mit/xf86-video-ati/dist/src/r600_reg_auto_r6xx.h
  // See r200UpdateWindow:
  // https://github.com/freedreno/mesa/blob/master/src/mesa/drivers/dri/r200/r200_state.c
  auto pa_sc_window_offset = regs.Get<reg::PA_SC_WINDOW_OFFSET>();

  // Viewport.
  VkViewport viewport;
  if (viewport_info.xy_extent[0] && viewport_info.xy_extent[1]) {
    viewport.x = float(viewport_info.xy_offset[0]);
    viewport.y = float(viewport_info.xy_offset[1]);
    viewport.width = float(viewport_info.xy_extent[0]);
    viewport.height = float(viewport_info.xy_extent[1]);
  } else {
    // Vulkan viewport width must be greater than 0.0f, but the Xenia  viewport
    // may be empty for various reasons - set the viewport to outside the
    // framebuffer.
    viewport.x = -1.0f;
    viewport.y = -1.0f;
    viewport.width = 1.0f;
    viewport.height = 1.0f;
  }
  viewport.minDepth = viewport_info.z_min;
  viewport.maxDepth = viewport_info.z_max;
  SetViewport(viewport);

  // Scissor.
  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);
  // Scale the scissor to match the render target resolution scale
  scissor.offset[0] *= draw_resolution_scale_x;
  scissor.offset[1] *= draw_resolution_scale_y;
  scissor.extent[0] *= draw_resolution_scale_x;
  scissor.extent[1] *= draw_resolution_scale_y;
  VkRect2D scissor_rect;
  scissor_rect.offset.x = int32_t(scissor.offset[0]);
  scissor_rect.offset.y = int32_t(scissor.offset[1]);
  scissor_rect.extent.width = scissor.extent[0];
  scissor_rect.extent.height = scissor.extent[1];
  SetScissor(scissor_rect);

  if (render_target_cache_->GetPath() ==
      RenderTargetCache::Path::kHostRenderTargets) {
    // Depth bias.
    float depth_bias_constant_factor, depth_bias_slope_factor;
    draw_util::GetPreferredFacePolygonOffset(regs, primitive_polygonal,
                                             depth_bias_slope_factor,
                                             depth_bias_constant_factor);
    depth_bias_constant_factor *=
        regs.Get<reg::RB_DEPTH_INFO>().depth_format ==
                xenos::DepthRenderTargetFormat::kD24S8
            ? draw_util::kD3D10PolygonOffsetFactorUnorm24
            : draw_util::kD3D10PolygonOffsetFactorFloat24;
    // With non-square resolution scaling, make sure the worst-case impact is
    // reverted (slope only along the scaled axis), thus max. More bias is
    // better than less bias, because less bias means Z fighting with the
    // background is more likely.
    depth_bias_slope_factor *=
        xenos::kPolygonOffsetScaleSubpixelUnit *
        float(std::max(render_target_cache_->draw_resolution_scale_x(),
                       render_target_cache_->draw_resolution_scale_y()));
    // std::memcmp instead of != so in case of NaN, every draw won't be
    // invalidating it.
    dynamic_depth_bias_update_needed_ |=
        std::memcmp(&dynamic_depth_bias_constant_factor_,
                    &depth_bias_constant_factor, sizeof(float)) != 0;
    dynamic_depth_bias_update_needed_ |=
        std::memcmp(&dynamic_depth_bias_slope_factor_, &depth_bias_slope_factor,
                    sizeof(float)) != 0;
    if (dynamic_depth_bias_update_needed_) {
      dynamic_depth_bias_constant_factor_ = depth_bias_constant_factor;
      dynamic_depth_bias_slope_factor_ = depth_bias_slope_factor;
      deferred_command_buffer_.CmdVkSetDepthBias(
          dynamic_depth_bias_constant_factor_, 0.0f,
          dynamic_depth_bias_slope_factor_);
      dynamic_depth_bias_update_needed_ = false;
    }

    // Blend constants.
    float blend_constants[] = {
        regs.Get<float>(XE_GPU_REG_RB_BLEND_RED),
        regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN),
        regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE),
        regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA),
    };
    dynamic_blend_constants_update_needed_ |=
        std::memcmp(dynamic_blend_constants_, blend_constants,
                    sizeof(float) * 4) != 0;
    if (dynamic_blend_constants_update_needed_) {
      std::memcpy(dynamic_blend_constants_, blend_constants, sizeof(float) * 4);
      deferred_command_buffer_.CmdVkSetBlendConstants(dynamic_blend_constants_);
      dynamic_blend_constants_update_needed_ = false;
    }

    // Stencil masks and references.
    // Due to pretty complex conditions involving registers not directly related
    // to stencil (primitive type, culling), changing the values only when
    // stencil is actually needed. However, due to the way dynamic state needs
    // to be set in Vulkan, which doesn't take into account whether the state
    // actually has effect on drawing, and because the masks and the references
    // are always dynamic in Xenia guest pipelines, they must be set in the
    // command buffer before any draw.
    if (normalized_depth_control.stencil_enable) {
      Register stencil_ref_mask_front_reg, stencil_ref_mask_back_reg;
      if (primitive_polygonal && normalized_depth_control.backface_enable) {
        if (GetVulkanDevice()->properties().separateStencilMaskRef) {
          stencil_ref_mask_front_reg = XE_GPU_REG_RB_STENCILREFMASK;
          stencil_ref_mask_back_reg = XE_GPU_REG_RB_STENCILREFMASK_BF;
        } else {
          // Choose the back face values only if drawing only back faces.
          stencil_ref_mask_front_reg =
              regs.Get<reg::PA_SU_SC_MODE_CNTL>().cull_front
                  ? XE_GPU_REG_RB_STENCILREFMASK_BF
                  : XE_GPU_REG_RB_STENCILREFMASK;
          stencil_ref_mask_back_reg = stencil_ref_mask_front_reg;
        }
      } else {
        stencil_ref_mask_front_reg = XE_GPU_REG_RB_STENCILREFMASK;
        stencil_ref_mask_back_reg = XE_GPU_REG_RB_STENCILREFMASK;
      }
      auto stencil_ref_mask_front =
          regs.Get<reg::RB_STENCILREFMASK>(stencil_ref_mask_front_reg);
      auto stencil_ref_mask_back =
          regs.Get<reg::RB_STENCILREFMASK>(stencil_ref_mask_back_reg);
      // Compare mask.
      dynamic_stencil_compare_mask_front_update_needed_ |=
          dynamic_stencil_compare_mask_front_ !=
          stencil_ref_mask_front.stencilmask;
      dynamic_stencil_compare_mask_front_ = stencil_ref_mask_front.stencilmask;
      dynamic_stencil_compare_mask_back_update_needed_ |=
          dynamic_stencil_compare_mask_back_ !=
          stencil_ref_mask_back.stencilmask;
      dynamic_stencil_compare_mask_back_ = stencil_ref_mask_back.stencilmask;
      // Write mask.
      dynamic_stencil_write_mask_front_update_needed_ |=
          dynamic_stencil_write_mask_front_ !=
          stencil_ref_mask_front.stencilwritemask;
      dynamic_stencil_write_mask_front_ =
          stencil_ref_mask_front.stencilwritemask;
      dynamic_stencil_write_mask_back_update_needed_ |=
          dynamic_stencil_write_mask_back_ !=
          stencil_ref_mask_back.stencilwritemask;
      dynamic_stencil_write_mask_back_ = stencil_ref_mask_back.stencilwritemask;
      // Reference.
      dynamic_stencil_reference_front_update_needed_ |=
          dynamic_stencil_reference_front_ != stencil_ref_mask_front.stencilref;
      dynamic_stencil_reference_front_ = stencil_ref_mask_front.stencilref;
      dynamic_stencil_reference_back_update_needed_ |=
          dynamic_stencil_reference_back_ != stencil_ref_mask_back.stencilref;
      dynamic_stencil_reference_back_ = stencil_ref_mask_back.stencilref;
    }
    // Using VK_STENCIL_FACE_FRONT_AND_BACK for higher safety when running on
    // the Vulkan portability subset without separateStencilMaskRef.
    if (dynamic_stencil_compare_mask_front_update_needed_ ||
        dynamic_stencil_compare_mask_back_update_needed_) {
      if (dynamic_stencil_compare_mask_front_ ==
          dynamic_stencil_compare_mask_back_) {
        deferred_command_buffer_.CmdVkSetStencilCompareMask(
            VK_STENCIL_FACE_FRONT_AND_BACK,
            dynamic_stencil_compare_mask_front_);
      } else {
        if (dynamic_stencil_compare_mask_front_update_needed_) {
          deferred_command_buffer_.CmdVkSetStencilCompareMask(
              VK_STENCIL_FACE_FRONT_BIT, dynamic_stencil_compare_mask_front_);
        }
        if (dynamic_stencil_compare_mask_back_update_needed_) {
          deferred_command_buffer_.CmdVkSetStencilCompareMask(
              VK_STENCIL_FACE_BACK_BIT, dynamic_stencil_compare_mask_back_);
        }
      }
      dynamic_stencil_compare_mask_front_update_needed_ = false;
      dynamic_stencil_compare_mask_back_update_needed_ = false;
    }
    if (dynamic_stencil_write_mask_front_update_needed_ ||
        dynamic_stencil_write_mask_back_update_needed_) {
      if (dynamic_stencil_write_mask_front_ ==
          dynamic_stencil_write_mask_back_) {
        deferred_command_buffer_.CmdVkSetStencilWriteMask(
            VK_STENCIL_FACE_FRONT_AND_BACK, dynamic_stencil_write_mask_front_);
      } else {
        if (dynamic_stencil_write_mask_front_update_needed_) {
          deferred_command_buffer_.CmdVkSetStencilWriteMask(
              VK_STENCIL_FACE_FRONT_BIT, dynamic_stencil_write_mask_front_);
        }
        if (dynamic_stencil_write_mask_back_update_needed_) {
          deferred_command_buffer_.CmdVkSetStencilWriteMask(
              VK_STENCIL_FACE_BACK_BIT, dynamic_stencil_write_mask_back_);
        }
      }
      dynamic_stencil_write_mask_front_update_needed_ = false;
      dynamic_stencil_write_mask_back_update_needed_ = false;
    }
    if (dynamic_stencil_reference_front_update_needed_ ||
        dynamic_stencil_reference_back_update_needed_) {
      if (dynamic_stencil_reference_front_ == dynamic_stencil_reference_back_) {
        deferred_command_buffer_.CmdVkSetStencilReference(
            VK_STENCIL_FACE_FRONT_AND_BACK, dynamic_stencil_reference_front_);
      } else {
        if (dynamic_stencil_reference_front_update_needed_) {
          deferred_command_buffer_.CmdVkSetStencilReference(
              VK_STENCIL_FACE_FRONT_BIT, dynamic_stencil_reference_front_);
        }
        if (dynamic_stencil_reference_back_update_needed_) {
          deferred_command_buffer_.CmdVkSetStencilReference(
              VK_STENCIL_FACE_BACK_BIT, dynamic_stencil_reference_back_);
        }
      }
      dynamic_stencil_reference_front_update_needed_ = false;
      dynamic_stencil_reference_back_update_needed_ = false;
    }
  }

  // TODO(Triang3l): VK_EXT_extended_dynamic_state and
  // VK_EXT_extended_dynamic_state2.
}

// XeniaDestiny: host render target path - which targets get their shader
// output clamped to the guest format's range (env XDR_RT_CLAMP mask: bit 0 =
// 16_16 / 16_16_16_16 stored as float16 (-32...32), bit 1 = 7e3 stored as
// float16 (0...31.875, alpha 0...1)).
static uint32_t XdrRtClampMask() {
  static const uint32_t mask = [] {
    const char* e = std::getenv("XDR_RT_CLAMP");
    uint32_t m = e && e[0] ? uint32_t(std::strtoul(e, nullptr, 0)) & 3 : 0;
    XELOGI("XDR: host render target output clamp mask {} (XDR_RT_CLAMP; bit 0 "
           "= float16-stored 16-bit fixed, bit 1 = 7e3)",
           m);
    return m;
  }();
  return mask;
}

bool VulkanCommandProcessor::XdrRtClampTarget(
    xenos::ColorRenderTargetFormat format) const {
  uint32_t mask = XdrRtClampMask();
  if (!mask || render_target_cache_->GetPath() !=
                   RenderTargetCache::Path::kHostRenderTargets) {
    return false;
  }
  if (format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT ||
      format ==
          xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16) {
    return (mask & 2) != 0;
  }
  return (mask & 1) != 0 && render_target_cache_->IsColorFixed16AsFloat(format);
}

void VulkanCommandProcessor::UpdateSystemConstantValues(
    bool primitive_polygonal,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    bool shader_32bit_index_dma, const draw_util::ViewportInfo& viewport_info,
    uint32_t used_texture_mask, reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  const RegisterFile& regs = *register_file_;
  auto pa_cl_vte_cntl = regs.Get<reg::PA_CL_VTE_CNTL>();
  auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  auto rb_alpha_ref = regs.Get<float>(XE_GPU_REG_RB_ALPHA_REF);
  auto rb_colorcontrol = regs.Get<reg::RB_COLORCONTROL>();
  auto rb_depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  auto rb_stencilrefmask = regs.Get<reg::RB_STENCILREFMASK>();
  auto rb_stencilrefmask_bf =
      regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK_BF);
  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  auto vgt_draw_initiator = regs.Get<reg::VGT_DRAW_INITIATOR>();
  auto vgt_indx_offset = regs.Get<int32_t>(XE_GPU_REG_VGT_INDX_OFFSET);

  bool edram_fragment_shader_interlock =
      render_target_cache_->GetPath() ==
      RenderTargetCache::Path::kPixelShaderInterlock;
  uint32_t draw_resolution_scale_x = texture_cache_->draw_resolution_scale_x();
  uint32_t draw_resolution_scale_y = texture_cache_->draw_resolution_scale_y();

  // Get the color info register values for each render target. Also, for FSI,
  // exclude components that don't exist in the format from the write mask.
  // Don't exclude fully overlapping render targets, however - two render
  // targets with the same base address are used in the lighting pass of
  // 4D5307E6, for example, with the needed one picked with dynamic control
  // flow.
  reg::RB_COLOR_INFO color_infos[xenos::kMaxColorRenderTargets];
  float rt_clamp[4][4];
  // Two UINT32_MAX if no components actually existing in the RT are written.
  uint32_t rt_keep_masks[4][2];
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    auto color_info = regs.Get<reg::RB_COLOR_INFO>(
        reg::RB_COLOR_INFO::rt_register_indices[i]);
    color_infos[i] = color_info;
    if (edram_fragment_shader_interlock ||
        XdrRtClampTarget(color_info.color_format)) {  // XeniaDestiny
      RenderTargetCache::GetPSIColorFormatInfo(
          color_info.color_format, (normalized_color_mask >> (i * 4)) & 0b1111,
          rt_clamp[i][0], rt_clamp[i][1], rt_clamp[i][2], rt_clamp[i][3],
          rt_keep_masks[i][0], rt_keep_masks[i][1]);
    }
  }

  // Disable depth and stencil if it aliases a color render target (for
  // instance, during the XBLA logo in 58410954, though depth writing is already
  // disabled there).
  bool depth_stencil_enabled = normalized_depth_control.stencil_enable ||
                               normalized_depth_control.z_enable;
  if (edram_fragment_shader_interlock && depth_stencil_enabled) {
    for (uint32_t i = 0; i < 4; ++i) {
      if (rb_depth_info.depth_base == color_infos[i].color_base &&
          (rt_keep_masks[i][0] != UINT32_MAX ||
           rt_keep_masks[i][1] != UINT32_MAX)) {
        depth_stencil_enabled = false;
        break;
      }
    }
  }

  bool dirty = false;

  // Flags.
  uint32_t flags = 0;
  // Vertex index shader loading.
  if (shader_32bit_index_dma) {
    flags |= SpirvShaderTranslator::kSysFlag_VertexIndexLoad;
  }
  if (primitive_processing_result.index_buffer_type ==
      PrimitiveProcessor::ProcessedIndexBufferType::kHostBuiltinForDMA) {
    flags |= SpirvShaderTranslator::kSysFlag_ComputeOrPrimitiveVertexIndexLoad;
    if (vgt_draw_initiator.index_size == xenos::IndexFormat::kInt32) {
      flags |= SpirvShaderTranslator ::
          kSysFlag_ComputeOrPrimitiveVertexIndexLoad32Bit;
    }
  }
  // W0 division control.
  // http://www.x.org/docs/AMD/old/evergreen_3D_registers_v2.pdf
  // 8: VTX_XY_FMT = true: the incoming XY have already been multiplied by 1/W0.
  //               = false: multiply the X, Y coordinates by 1/W0.
  // 9: VTX_Z_FMT = true: the incoming Z has already been multiplied by 1/W0.
  //              = false: multiply the Z coordinate by 1/W0.
  // 10: VTX_W0_FMT = true: the incoming W0 is not 1/W0. Perform the reciprocal
  //                        to get 1/W0.
  if (pa_cl_vte_cntl.vtx_xy_fmt) {
    flags |= SpirvShaderTranslator::kSysFlag_XYDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_z_fmt) {
    flags |= SpirvShaderTranslator::kSysFlag_ZDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_w0_fmt) {
    flags |= SpirvShaderTranslator::kSysFlag_WNotReciprocal;
  }
  // Whether the primitive is polygonal, and gl_FrontFacing matters.
  if (primitive_polygonal) {
    flags |= SpirvShaderTranslator::kSysFlag_PrimitivePolygonal;
  }
  // Primitive type.
  if (draw_util::IsPrimitiveLine(regs)) {
    flags |= SpirvShaderTranslator::kSysFlag_PrimitiveLine;
  }
  // MSAA sample count.
  flags |= uint32_t(rb_surface_info.msaa_samples)
           << SpirvShaderTranslator::kSysFlag_MsaaSamples_Shift;
  // Depth format.
  if (rb_depth_info.depth_format == xenos::DepthRenderTargetFormat::kD24FS8) {
    flags |= SpirvShaderTranslator::kSysFlag_DepthFloat24;
  }
  // Alpha test.
  xenos::CompareFunction alpha_test_function =
      rb_colorcontrol.alpha_test_enable ? rb_colorcontrol.alpha_func
                                        : xenos::CompareFunction::kAlways;
  flags |= uint32_t(alpha_test_function)
           << SpirvShaderTranslator::kSysFlag_AlphaPassIfLess_Shift;
  // Gamma writing.
  // TODO(Triang3l): Gamma as unorm8 check.
  if (!edram_fragment_shader_interlock) {
    for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (color_infos[i].color_format ==
          xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
        flags |= SpirvShaderTranslator::kSysFlag_ConvertColor0ToGamma << i;
      }
      // XeniaDestiny: saturate the output to the guest range for targets
      // whose host format does not (edram_rt_clamp, filled below).
      if (XdrRtClampTarget(color_infos[i].color_format)) {
        flags |= SpirvShaderTranslator::kSysFlag_ClampColor0ToFixed16 << i;
      }
    }
  }
  if (edram_fragment_shader_interlock && depth_stencil_enabled) {
    flags |= SpirvShaderTranslator::kSysFlag_FSIDepthStencil;
    if (normalized_depth_control.z_enable) {
      flags |= uint32_t(normalized_depth_control.zfunc)
               << SpirvShaderTranslator::kSysFlag_FSIDepthPassIfLess_Shift;
      if (normalized_depth_control.z_write_enable) {
        flags |= SpirvShaderTranslator::kSysFlag_FSIDepthWrite;
      }
    } else {
      // In case stencil is used without depth testing - always pass, and
      // don't modify the stored depth.
      flags |= SpirvShaderTranslator::kSysFlag_FSIDepthPassIfLess |
               SpirvShaderTranslator::kSysFlag_FSIDepthPassIfEqual |
               SpirvShaderTranslator::kSysFlag_FSIDepthPassIfGreater;
    }
    if (normalized_depth_control.stencil_enable) {
      flags |= SpirvShaderTranslator::kSysFlag_FSIStencilTest;
    }
    // Hint - if not applicable to the shader, will not have effect.
    if (alpha_test_function == xenos::CompareFunction::kAlways &&
        !rb_colorcontrol.alpha_to_mask_enable) {
      flags |= SpirvShaderTranslator::kSysFlag_FSIDepthStencilEarlyWrite;
    }
  }
  dirty |= system_constants_.flags != flags;
  system_constants_.flags = flags;

  // Index buffer address for loading in the shaders.
  if (flags &
      (SpirvShaderTranslator::kSysFlag_VertexIndexLoad |
       SpirvShaderTranslator::kSysFlag_ComputeOrPrimitiveVertexIndexLoad)) {
    dirty |= system_constants_.vertex_index_load_address !=
             primitive_processing_result.guest_index_base;
    system_constants_.vertex_index_load_address =
        primitive_processing_result.guest_index_base;
  }

  // Index or tessellation edge factor buffer endianness.
  dirty |= system_constants_.vertex_index_endian !=
           primitive_processing_result.host_shader_index_endian;
  system_constants_.vertex_index_endian =
      primitive_processing_result.host_shader_index_endian;

  // Vertex index offset.
  dirty |= system_constants_.vertex_base_index != vgt_indx_offset;
  system_constants_.vertex_base_index = vgt_indx_offset;

  // XeniaDestiny: vertex index clamp range (XDR_VTX_CLAMP, used by the
  // translated vertex shader as in the DXBC translator).
  {
    uint32_t vgt_min_vtx_indx = regs.Get<reg::VGT_MIN_VTX_INDX>().min_indx;
    uint32_t vgt_max_vtx_indx = regs.Get<reg::VGT_MAX_VTX_INDX>().max_indx;
    dirty |= system_constants_.vertex_index_min != vgt_min_vtx_indx;
    dirty |= system_constants_.vertex_index_max != vgt_max_vtx_indx;
    system_constants_.vertex_index_min = vgt_min_vtx_indx;
    system_constants_.vertex_index_max = vgt_max_vtx_indx;
    const XdrGpuState& xg = XdrGpu();
    uint32_t xdr_controls =
        (xg.ps_depth ? SpirvShaderTranslator::kXdrControlPsDepth : 0) |
        (xg.vtx_clamp ? SpirvShaderTranslator::kXdrControlVtxClamp : 0) |
        (xg.vtx_kill ? SpirvShaderTranslator::kXdrControlVtxKill : 0) |
        (regs.Get<reg::PA_CL_CLIP_CNTL>().vtx_kill_or
             ? SpirvShaderTranslator::kXdrControlVtxKillOr
             : 0);
    dirty |= system_constants_.xdr_controls != xdr_controls;
    system_constants_.xdr_controls = xdr_controls;
  }

  // Conversion to host normalized device coordinates.
  for (uint32_t i = 0; i < 3; ++i) {
    dirty |= system_constants_.ndc_scale[i] != viewport_info.ndc_scale[i];
    dirty |= system_constants_.ndc_offset[i] != viewport_info.ndc_offset[i];
    system_constants_.ndc_scale[i] = viewport_info.ndc_scale[i];
    system_constants_.ndc_offset[i] = viewport_info.ndc_offset[i];
  }

  // Point size.
  if (vgt_draw_initiator.prim_type == xenos::PrimitiveType::kPointList) {
    auto pa_su_point_minmax = regs.Get<reg::PA_SU_POINT_MINMAX>();
    auto pa_su_point_size = regs.Get<reg::PA_SU_POINT_SIZE>();
    float point_vertex_diameter_min =
        float(pa_su_point_minmax.min_size) * (2.0f / 16.0f);
    float point_vertex_diameter_max =
        float(pa_su_point_minmax.max_size) * (2.0f / 16.0f);
    float point_constant_diameter_x =
        float(pa_su_point_size.width) * (2.0f / 16.0f);
    float point_constant_diameter_y =
        float(pa_su_point_size.height) * (2.0f / 16.0f);
    dirty |= system_constants_.point_vertex_diameter_min !=
             point_vertex_diameter_min;
    dirty |= system_constants_.point_vertex_diameter_max !=
             point_vertex_diameter_max;
    dirty |= system_constants_.point_constant_diameter[0] !=
             point_constant_diameter_x;
    dirty |= system_constants_.point_constant_diameter[1] !=
             point_constant_diameter_y;
    system_constants_.point_vertex_diameter_min = point_vertex_diameter_min;
    system_constants_.point_vertex_diameter_max = point_vertex_diameter_max;
    system_constants_.point_constant_diameter[0] = point_constant_diameter_x;
    system_constants_.point_constant_diameter[1] = point_constant_diameter_y;
    // 2 because 1 in the NDC is half of the viewport's axis, 0.5 for diameter
    // to radius conversion to avoid multiplying the per-vertex diameter by an
    // additional constant in the shader.
    float point_screen_diameter_to_ndc_radius_x =
        (/* 0.5f * 2.0f * */ float(draw_resolution_scale_x)) /
        std::max(viewport_info.xy_extent[0], uint32_t(1));
    float point_screen_diameter_to_ndc_radius_y =
        (/* 0.5f * 2.0f * */ float(draw_resolution_scale_y)) /
        std::max(viewport_info.xy_extent[1], uint32_t(1));
    dirty |= system_constants_.point_screen_diameter_to_ndc_radius[0] !=
             point_screen_diameter_to_ndc_radius_x;
    dirty |= system_constants_.point_screen_diameter_to_ndc_radius[1] !=
             point_screen_diameter_to_ndc_radius_y;
    system_constants_.point_screen_diameter_to_ndc_radius[0] =
        point_screen_diameter_to_ndc_radius_x;
    system_constants_.point_screen_diameter_to_ndc_radius[1] =
        point_screen_diameter_to_ndc_radius_y;
  }

  // Texture signedness / gamma.
  {
    uint32_t textures_remaining = used_texture_mask;
    uint32_t texture_index;
    while (xe::bit_scan_forward(textures_remaining, &texture_index)) {
      textures_remaining &= ~(UINT32_C(1) << texture_index);
      uint32_t& texture_signs_uint =
          system_constants_.texture_swizzled_signs[texture_index >> 2];
      uint32_t texture_signs_shift = 8 * (texture_index & 3);
      uint8_t texture_signs =
          texture_cache_->GetActiveTextureSwizzledSigns(texture_index);
      uint32_t texture_signs_shifted = uint32_t(texture_signs)
                                       << texture_signs_shift;
      uint32_t texture_signs_mask = ((UINT32_C(1) << 8) - 1)
                                    << texture_signs_shift;
      dirty |=
          (texture_signs_uint & texture_signs_mask) != texture_signs_shifted;
      texture_signs_uint =
          (texture_signs_uint & ~texture_signs_mask) | texture_signs_shifted;
    }
  }

  // Texture host swizzle in the shader.
  if (!GetVulkanDevice()->properties().imageViewFormatSwizzle) {
    uint32_t textures_remaining = used_texture_mask;
    uint32_t texture_index;
    while (xe::bit_scan_forward(textures_remaining, &texture_index)) {
      textures_remaining &= ~(UINT32_C(1) << texture_index);
      uint32_t& texture_swizzles_uint =
          system_constants_.texture_swizzles[texture_index >> 1];
      uint32_t texture_swizzle_shift = 12 * (texture_index & 1);
      uint32_t texture_swizzle =
          texture_cache_->GetActiveTextureHostSwizzle(texture_index);
      uint32_t texture_swizzle_shifted = uint32_t(texture_swizzle)
                                         << texture_swizzle_shift;
      uint32_t texture_swizzle_mask = ((UINT32_C(1) << 12) - 1)
                                      << texture_swizzle_shift;
      dirty |= (texture_swizzles_uint & texture_swizzle_mask) !=
               texture_swizzle_shifted;
      texture_swizzles_uint = (texture_swizzles_uint & ~texture_swizzle_mask) |
                              texture_swizzle_shifted;
    }
  }

  // Alpha test.
  dirty |= system_constants_.alpha_test_reference != rb_alpha_ref;
  system_constants_.alpha_test_reference = rb_alpha_ref;

  uint32_t edram_tile_dwords_scaled =
      xenos::kEdramTileWidthSamples * xenos::kEdramTileHeightSamples *
      (draw_resolution_scale_x * draw_resolution_scale_y);

  // EDRAM pitch for FSI render target writing.
  if (edram_fragment_shader_interlock) {
    // Align, then multiply by 32bpp tile size in dwords.
    uint32_t edram_32bpp_tile_pitch_dwords_scaled =
        ((rb_surface_info.surface_pitch *
          (rb_surface_info.msaa_samples >= xenos::MsaaSamples::k4X ? 2 : 1)) +
         (xenos::kEdramTileWidthSamples - 1)) /
        xenos::kEdramTileWidthSamples * edram_tile_dwords_scaled;
    dirty |= system_constants_.edram_32bpp_tile_pitch_dwords_scaled !=
             edram_32bpp_tile_pitch_dwords_scaled;
    system_constants_.edram_32bpp_tile_pitch_dwords_scaled =
        edram_32bpp_tile_pitch_dwords_scaled;
  }

  // Color exponent bias and FSI render target writing.
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    reg::RB_COLOR_INFO color_info = color_infos[i];
    // Exponent bias is in bits 20:25 of RB_COLOR_INFO.
    int32_t color_exp_bias = color_info.color_exp_bias;
    // XeniaDestiny: no remap when the target is stored as float16.
    if (render_target_cache_->GetPath() ==
            RenderTargetCache::Path::kHostRenderTargets &&
        !render_target_cache_->IsColorFixed16AsFloat(
            color_info.color_format) &&
        (color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16 &&
             !render_target_cache_->IsFixedRG16TruncatedToMinus1To1() ||
         color_info.color_format ==
                 xenos::ColorRenderTargetFormat::k_16_16_16_16 &&
             !render_target_cache_->IsFixedRGBA16TruncatedToMinus1To1())) {
      // Remap from -32...32 to -1...1 by dividing the output values by 32,
      // losing blending correctness, but getting the full range.
      color_exp_bias -= 5;
    }
    float color_exp_bias_scale;
    *reinterpret_cast<int32_t*>(&color_exp_bias_scale) =
        UINT32_C(0x3F800000) + (color_exp_bias << 23);
    dirty |= system_constants_.color_exp_bias[i] != color_exp_bias_scale;
    system_constants_.color_exp_bias[i] = color_exp_bias_scale;
    // XeniaDestiny: output clamp range on the host render target path.
    if (!edram_fragment_shader_interlock &&
        XdrRtClampTarget(color_info.color_format)) {
      dirty |= std::memcmp(system_constants_.edram_rt_clamp[i], rt_clamp[i],
                           4 * sizeof(float)) != 0;
      std::memcpy(system_constants_.edram_rt_clamp[i], rt_clamp[i],
                  4 * sizeof(float));
    }
    if (edram_fragment_shader_interlock) {
      dirty |=
          system_constants_.edram_rt_keep_mask[i][0] != rt_keep_masks[i][0];
      system_constants_.edram_rt_keep_mask[i][0] = rt_keep_masks[i][0];
      dirty |=
          system_constants_.edram_rt_keep_mask[i][1] != rt_keep_masks[i][1];
      system_constants_.edram_rt_keep_mask[i][1] = rt_keep_masks[i][1];
      if (rt_keep_masks[i][0] != UINT32_MAX ||
          rt_keep_masks[i][1] != UINT32_MAX) {
        uint32_t rt_base_dwords_scaled =
            color_info.color_base * edram_tile_dwords_scaled;
        dirty |= system_constants_.edram_rt_base_dwords_scaled[i] !=
                 rt_base_dwords_scaled;
        system_constants_.edram_rt_base_dwords_scaled[i] =
            rt_base_dwords_scaled;
        uint32_t format_flags =
            RenderTargetCache::AddPSIColorFormatFlags(color_info.color_format);
        dirty |= system_constants_.edram_rt_format_flags[i] != format_flags;
        system_constants_.edram_rt_format_flags[i] = format_flags;
        uint32_t blend_factors_ops =
            regs[reg::RB_BLENDCONTROL::rt_register_indices[i]] & 0x1FFF1FFF;
        dirty |= system_constants_.edram_rt_blend_factors_ops[i] !=
                 blend_factors_ops;
        system_constants_.edram_rt_blend_factors_ops[i] = blend_factors_ops;
        // Can't do float comparisons here because NaNs would result in always
        // setting the dirty flag.
        dirty |= std::memcmp(system_constants_.edram_rt_clamp[i], rt_clamp[i],
                             4 * sizeof(float)) != 0;
        std::memcpy(system_constants_.edram_rt_clamp[i], rt_clamp[i],
                    4 * sizeof(float));
      }
    }
  }

  if (edram_fragment_shader_interlock) {
    uint32_t depth_base_dwords_scaled =
        rb_depth_info.depth_base * edram_tile_dwords_scaled;
    dirty |= system_constants_.edram_depth_base_dwords_scaled !=
             depth_base_dwords_scaled;
    system_constants_.edram_depth_base_dwords_scaled = depth_base_dwords_scaled;

    // For non-polygons, front polygon offset is used, and it's enabled if
    // POLY_OFFSET_PARA_ENABLED is set, for polygons, separate front and back
    // are used.
    float poly_offset_front_scale = 0.0f, poly_offset_front_offset = 0.0f;
    float poly_offset_back_scale = 0.0f, poly_offset_back_offset = 0.0f;
    if (primitive_polygonal) {
      if (pa_su_sc_mode_cntl.poly_offset_front_enable) {
        poly_offset_front_scale =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
        poly_offset_front_offset =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
      }
      if (pa_su_sc_mode_cntl.poly_offset_back_enable) {
        poly_offset_back_scale =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_SCALE);
        poly_offset_back_offset =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_OFFSET);
      }
    } else {
      if (pa_su_sc_mode_cntl.poly_offset_para_enable) {
        poly_offset_front_scale =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
        poly_offset_front_offset =
            regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
        poly_offset_back_scale = poly_offset_front_scale;
        poly_offset_back_offset = poly_offset_front_offset;
      }
    }
    // With non-square resolution scaling, make sure the worst-case impact is
    // reverted (slope only along the scaled axis), thus max. More bias is
    // better than less bias, because less bias means Z fighting with the
    // background is more likely.
    float poly_offset_scale_factor =
        xenos::kPolygonOffsetScaleSubpixelUnit *
        std::max(draw_resolution_scale_x, draw_resolution_scale_y);
    poly_offset_front_scale *= poly_offset_scale_factor;
    poly_offset_back_scale *= poly_offset_scale_factor;
    dirty |= system_constants_.edram_poly_offset_front_scale !=
             poly_offset_front_scale;
    system_constants_.edram_poly_offset_front_scale = poly_offset_front_scale;
    dirty |= system_constants_.edram_poly_offset_front_offset !=
             poly_offset_front_offset;
    system_constants_.edram_poly_offset_front_offset = poly_offset_front_offset;
    dirty |= system_constants_.edram_poly_offset_back_scale !=
             poly_offset_back_scale;
    system_constants_.edram_poly_offset_back_scale = poly_offset_back_scale;
    dirty |= system_constants_.edram_poly_offset_back_offset !=
             poly_offset_back_offset;
    system_constants_.edram_poly_offset_back_offset = poly_offset_back_offset;

    if (depth_stencil_enabled && normalized_depth_control.stencil_enable) {
      uint32_t stencil_front_reference_masks =
          rb_stencilrefmask.value & 0xFFFFFF;
      dirty |= system_constants_.edram_stencil_front_reference_masks !=
               stencil_front_reference_masks;
      system_constants_.edram_stencil_front_reference_masks =
          stencil_front_reference_masks;
      uint32_t stencil_func_ops =
          (normalized_depth_control.value >> 8) & ((1 << 12) - 1);
      dirty |=
          system_constants_.edram_stencil_front_func_ops != stencil_func_ops;
      system_constants_.edram_stencil_front_func_ops = stencil_func_ops;

      if (primitive_polygonal && normalized_depth_control.backface_enable) {
        uint32_t stencil_back_reference_masks =
            rb_stencilrefmask_bf.value & 0xFFFFFF;
        dirty |= system_constants_.edram_stencil_back_reference_masks !=
                 stencil_back_reference_masks;
        system_constants_.edram_stencil_back_reference_masks =
            stencil_back_reference_masks;
        uint32_t stencil_func_ops_bf =
            (normalized_depth_control.value >> 20) & ((1 << 12) - 1);
        dirty |= system_constants_.edram_stencil_back_func_ops !=
                 stencil_func_ops_bf;
        system_constants_.edram_stencil_back_func_ops = stencil_func_ops_bf;
      } else {
        dirty |= std::memcmp(system_constants_.edram_stencil_back,
                             system_constants_.edram_stencil_front,
                             2 * sizeof(uint32_t)) != 0;
        std::memcpy(system_constants_.edram_stencil_back,
                    system_constants_.edram_stencil_front,
                    2 * sizeof(uint32_t));
      }
    }

    dirty |= system_constants_.edram_blend_constant[0] !=
             regs.Get<float>(XE_GPU_REG_RB_BLEND_RED);
    system_constants_.edram_blend_constant[0] =
        regs.Get<float>(XE_GPU_REG_RB_BLEND_RED);
    dirty |= system_constants_.edram_blend_constant[1] !=
             regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN);
    system_constants_.edram_blend_constant[1] =
        regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN);
    dirty |= system_constants_.edram_blend_constant[2] !=
             regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE);
    system_constants_.edram_blend_constant[2] =
        regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE);
    dirty |= system_constants_.edram_blend_constant[3] !=
             regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA);
    system_constants_.edram_blend_constant[3] =
        regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA);
  }

  if (dirty) {
    current_constant_buffers_up_to_date_ &=
        ~(UINT32_C(1) << SpirvShaderTranslator::kConstantBufferSystem);
  }
}

bool VulkanCommandProcessor::UpdateBindings(const VulkanShader* vertex_shader,
                                            const VulkanShader* pixel_shader) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  const RegisterFile& regs = *register_file_;

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // Invalidate constant buffers and descriptors for changed data.

  // Float constants.
  // These are the constant base addresses/ranges for shaders.
  // We have these hardcoded right now cause nothing seems to differ on the Xbox
  // 360 (however, OpenGL ES on Adreno 200 on Android has different ranges).
  assert_true(regs[XE_GPU_REG_SQ_VS_CONST] == 0x000FF000 ||
              regs[XE_GPU_REG_SQ_VS_CONST] == 0x00000000);
  assert_true(regs[XE_GPU_REG_SQ_PS_CONST] == 0x000FF100 ||
              regs[XE_GPU_REG_SQ_PS_CONST] == 0x00000000);
  // Check if the float constant layout is still the same and get the counts.
  const Shader::ConstantRegisterMap& float_constant_map_vertex =
      vertex_shader->constant_register_map();
  uint32_t float_constant_count_vertex = float_constant_map_vertex.float_count;
  for (uint32_t i = 0; i < 4; ++i) {
    if (current_float_constant_map_vertex_[i] !=
        float_constant_map_vertex.float_bitmap[i]) {
      current_float_constant_map_vertex_[i] =
          float_constant_map_vertex.float_bitmap[i];
      // If no float constants at all, any buffer can be reused for them, so not
      // invalidating.
      if (float_constant_count_vertex) {
        current_constant_buffers_up_to_date_ &=
            ~(UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFloatVertex);
      }
    }
  }
  uint32_t float_constant_count_pixel = 0;
  if (pixel_shader != nullptr) {
    const Shader::ConstantRegisterMap& float_constant_map_pixel =
        pixel_shader->constant_register_map();
    float_constant_count_pixel = float_constant_map_pixel.float_count;
    for (uint32_t i = 0; i < 4; ++i) {
      if (current_float_constant_map_pixel_[i] !=
          float_constant_map_pixel.float_bitmap[i]) {
        current_float_constant_map_pixel_[i] =
            float_constant_map_pixel.float_bitmap[i];
        if (float_constant_count_pixel) {
          current_constant_buffers_up_to_date_ &= ~(
              UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFloatPixel);
        }
      }
    }
  } else {
    std::memset(current_float_constant_map_pixel_, 0,
                sizeof(current_float_constant_map_pixel_));
  }

  // Write the new constant buffers.
  constexpr uint32_t kAllConstantBuffersMask =
      (UINT32_C(1) << SpirvShaderTranslator::kConstantBufferCount) - 1;
  assert_zero(current_constant_buffers_up_to_date_ & ~kAllConstantBuffersMask);
  if ((current_constant_buffers_up_to_date_ & kAllConstantBuffersMask) !=
      kAllConstantBuffersMask) {
    current_graphics_descriptor_set_values_up_to_date_ &=
        ~(UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetConstants);
    size_t uniform_buffer_alignment =
        size_t(vulkan_device->properties().minUniformBufferOffsetAlignment);
    // System constants.
    if (!(current_constant_buffers_up_to_date_ &
          (UINT32_C(1) << SpirvShaderTranslator::kConstantBufferSystem))) {
      VkDescriptorBufferInfo& buffer_info = current_constant_buffer_infos_
          [SpirvShaderTranslator::kConstantBufferSystem];
      uint8_t* mapping = uniform_buffer_pool_->Request(
          frame_current_, sizeof(SpirvShaderTranslator::SystemConstants),
          uniform_buffer_alignment, buffer_info.buffer, buffer_info.offset);
      if (!mapping) {
        return false;
      }
      buffer_info.range = sizeof(SpirvShaderTranslator::SystemConstants);
      std::memcpy(mapping, &system_constants_,
                  sizeof(SpirvShaderTranslator::SystemConstants));
      current_constant_buffers_up_to_date_ |=
          UINT32_C(1) << SpirvShaderTranslator::kConstantBufferSystem;
    }
    // Vertex shader float constants.
    if (!(current_constant_buffers_up_to_date_ &
          (UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFloatVertex))) {
      VkDescriptorBufferInfo& buffer_info = current_constant_buffer_infos_
          [SpirvShaderTranslator::kConstantBufferFloatVertex];
      // Even if the shader doesn't need any float constants, a valid binding
      // must still be provided (the pipeline layout always has float constants,
      // for both the vertex shader and the pixel shader), so if the first draw
      // in the frame doesn't have float constants at all, still allocate a
      // dummy buffer.
      size_t float_constants_size =
          sizeof(float) * 4 *
          std::max(float_constant_count_vertex, UINT32_C(1));
      uint8_t* mapping = uniform_buffer_pool_->Request(
          frame_current_, float_constants_size, uniform_buffer_alignment,
          buffer_info.buffer, buffer_info.offset);
      if (!mapping) {
        return false;
      }
      buffer_info.range = VkDeviceSize(float_constants_size);
      for (uint32_t i = 0; i < 4; ++i) {
        uint64_t float_constant_map_entry =
            current_float_constant_map_vertex_[i];
        uint32_t float_constant_index;
        while (xe::bit_scan_forward(float_constant_map_entry,
                                    &float_constant_index)) {
          float_constant_map_entry &= ~(1ull << float_constant_index);
          std::memcpy(mapping,
                      &regs[XE_GPU_REG_SHADER_CONSTANT_000_X + (i << 8) +
                            (float_constant_index << 2)],
                      sizeof(float) * 4);
          mapping += sizeof(float) * 4;
        }
      }
      current_constant_buffers_up_to_date_ |=
          UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFloatVertex;
    }
    // Pixel shader float constants.
    if (!(current_constant_buffers_up_to_date_ &
          (UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFloatPixel))) {
      VkDescriptorBufferInfo& buffer_info = current_constant_buffer_infos_
          [SpirvShaderTranslator::kConstantBufferFloatPixel];
      size_t float_constants_size =
          sizeof(float) * 4 * std::max(float_constant_count_pixel, UINT32_C(1));
      uint8_t* mapping = uniform_buffer_pool_->Request(
          frame_current_, float_constants_size, uniform_buffer_alignment,
          buffer_info.buffer, buffer_info.offset);
      if (!mapping) {
        return false;
      }
      buffer_info.range = VkDeviceSize(float_constants_size);
      for (uint32_t i = 0; i < 4; ++i) {
        uint64_t float_constant_map_entry =
            current_float_constant_map_pixel_[i];
        uint32_t float_constant_index;
        while (xe::bit_scan_forward(float_constant_map_entry,
                                    &float_constant_index)) {
          float_constant_map_entry &= ~(1ull << float_constant_index);
          std::memcpy(mapping,
                      &regs[XE_GPU_REG_SHADER_CONSTANT_256_X + (i << 8) +
                            (float_constant_index << 2)],
                      sizeof(float) * 4);
          mapping += sizeof(float) * 4;
        }
      }
      current_constant_buffers_up_to_date_ |=
          UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFloatPixel;
    }
    // Bool and loop constants.
    if (!(current_constant_buffers_up_to_date_ &
          (UINT32_C(1) << SpirvShaderTranslator::kConstantBufferBoolLoop))) {
      VkDescriptorBufferInfo& buffer_info = current_constant_buffer_infos_
          [SpirvShaderTranslator::kConstantBufferBoolLoop];
      constexpr size_t kBoolLoopConstantsSize = sizeof(uint32_t) * (8 + 32);
      uint8_t* mapping = uniform_buffer_pool_->Request(
          frame_current_, kBoolLoopConstantsSize, uniform_buffer_alignment,
          buffer_info.buffer, buffer_info.offset);
      if (!mapping) {
        return false;
      }
      buffer_info.range = VkDeviceSize(kBoolLoopConstantsSize);
      std::memcpy(mapping, &regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031],
                  kBoolLoopConstantsSize);
      current_constant_buffers_up_to_date_ |=
          UINT32_C(1) << SpirvShaderTranslator::kConstantBufferBoolLoop;
    }
    // Fetch constants.
    if (!(current_constant_buffers_up_to_date_ &
          (UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFetch))) {
      VkDescriptorBufferInfo& buffer_info = current_constant_buffer_infos_
          [SpirvShaderTranslator::kConstantBufferFetch];
      constexpr size_t kFetchConstantsSize = sizeof(uint32_t) * 6 * 32;
      uint8_t* mapping = uniform_buffer_pool_->Request(
          frame_current_, kFetchConstantsSize, uniform_buffer_alignment,
          buffer_info.buffer, buffer_info.offset);
      if (!mapping) {
        return false;
      }
      buffer_info.range = VkDeviceSize(kFetchConstantsSize);
      std::memcpy(mapping, &regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0],
                  kFetchConstantsSize);
      current_constant_buffers_up_to_date_ |=
          UINT32_C(1) << SpirvShaderTranslator::kConstantBufferFetch;
    }
  }

  // Textures and samplers.
  const std::vector<VulkanShader::SamplerBinding>& samplers_vertex =
      vertex_shader->GetSamplerBindingsAfterTranslation();
  const std::vector<VulkanShader::TextureBinding>& textures_vertex =
      vertex_shader->GetTextureBindingsAfterTranslation();
  uint32_t sampler_count_vertex = uint32_t(samplers_vertex.size());
  uint32_t texture_count_vertex = uint32_t(textures_vertex.size());
  const std::vector<VulkanShader::SamplerBinding>* samplers_pixel;
  const std::vector<VulkanShader::TextureBinding>* textures_pixel;
  uint32_t sampler_count_pixel, texture_count_pixel;
  if (pixel_shader) {
    samplers_pixel = &pixel_shader->GetSamplerBindingsAfterTranslation();
    textures_pixel = &pixel_shader->GetTextureBindingsAfterTranslation();
    sampler_count_pixel = uint32_t(samplers_pixel->size());
    texture_count_pixel = uint32_t(textures_pixel->size());
  } else {
    samplers_pixel = nullptr;
    textures_pixel = nullptr;
    sampler_count_pixel = 0;
    texture_count_pixel = 0;
  }
  // TODO(Triang3l): Reuse texture and sampler bindings if not changed.
  current_graphics_descriptor_set_values_up_to_date_ &=
      ~((UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetTexturesVertex) |
        (UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetTexturesPixel));

  // Make sure new descriptor sets are bound to the command buffer.

  current_graphics_descriptor_sets_bound_up_to_date_ &=
      current_graphics_descriptor_set_values_up_to_date_;

  // Fill the texture and sampler write image infos.

  bool write_vertex_textures =
      (texture_count_vertex || sampler_count_vertex) &&
      !(current_graphics_descriptor_set_values_up_to_date_ &
        (UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetTexturesVertex));
  bool write_pixel_textures =
      (texture_count_pixel || sampler_count_pixel) &&
      !(current_graphics_descriptor_set_values_up_to_date_ &
        (UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetTexturesPixel));
  descriptor_write_image_info_.clear();
  descriptor_write_image_info_.reserve(
      (write_vertex_textures ? texture_count_vertex + sampler_count_vertex
                             : 0) +
      (write_pixel_textures ? texture_count_pixel + sampler_count_pixel : 0));
  size_t vertex_texture_image_info_offset = descriptor_write_image_info_.size();
  if (write_vertex_textures && texture_count_vertex) {
    for (const VulkanShader::TextureBinding& texture_binding :
         textures_vertex) {
      VkDescriptorImageInfo& descriptor_image_info =
          descriptor_write_image_info_.emplace_back();
      descriptor_image_info.imageView =
          texture_cache_->GetActiveBindingOrNullImageView(
              texture_binding.fetch_constant, texture_binding.dimension,
              bool(texture_binding.is_signed));
      descriptor_image_info.imageLayout =
          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
  }
  size_t vertex_sampler_image_info_offset = descriptor_write_image_info_.size();
  if (write_vertex_textures && sampler_count_vertex) {
    for (const std::pair<VulkanTextureCache::SamplerParameters, VkSampler>&
             sampler_pair : current_samplers_vertex_) {
      VkDescriptorImageInfo& descriptor_image_info =
          descriptor_write_image_info_.emplace_back();
      descriptor_image_info.sampler = sampler_pair.second;
    }
  }
  size_t pixel_texture_image_info_offset = descriptor_write_image_info_.size();
  if (write_pixel_textures && texture_count_pixel) {
    for (const VulkanShader::TextureBinding& texture_binding :
         *textures_pixel) {
      VkDescriptorImageInfo& descriptor_image_info =
          descriptor_write_image_info_.emplace_back();
      descriptor_image_info.imageView =
          texture_cache_->GetActiveBindingOrNullImageView(
              texture_binding.fetch_constant, texture_binding.dimension,
              bool(texture_binding.is_signed));
      descriptor_image_info.imageLayout =
          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
  }
  size_t pixel_sampler_image_info_offset = descriptor_write_image_info_.size();
  if (write_pixel_textures && sampler_count_pixel) {
    for (const std::pair<VulkanTextureCache::SamplerParameters, VkSampler>&
             sampler_pair : current_samplers_pixel_) {
      VkDescriptorImageInfo& descriptor_image_info =
          descriptor_write_image_info_.emplace_back();
      descriptor_image_info.sampler = sampler_pair.second;
    }
  }

  // Write the new descriptor sets.

  // Consecutive bindings updated via a single VkWriteDescriptorSet must have
  // identical stage flags, but for the constants they vary. Plus vertex and
  // pixel texture images and samplers.
  std::array<VkWriteDescriptorSet,
             SpirvShaderTranslator::kConstantBufferCount + 2 * 2>
      write_descriptor_sets;
  uint32_t write_descriptor_set_count = 0;
  uint32_t write_descriptor_set_bits = 0;
  assert_not_zero(
      current_graphics_descriptor_set_values_up_to_date_ &
      (UINT32_C(1)
       << SpirvShaderTranslator::kDescriptorSetSharedMemoryAndEdram));
  // Constant buffers.
  if (!(current_graphics_descriptor_set_values_up_to_date_ &
        (UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetConstants))) {
    VkDescriptorSet constants_descriptor_set;
    if (!constants_transient_descriptors_free_.empty()) {
      constants_descriptor_set = constants_transient_descriptors_free_.back();
      constants_transient_descriptors_free_.pop_back();
    } else {
      VkDescriptorPoolSize constants_descriptor_count;
      constants_descriptor_count.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      constants_descriptor_count.descriptorCount =
          SpirvShaderTranslator::kConstantBufferCount;
      constants_descriptor_set =
          transient_descriptor_allocator_uniform_buffer_.Allocate(
              descriptor_set_layout_constants_, &constants_descriptor_count, 1);
      if (constants_descriptor_set == VK_NULL_HANDLE) {
        return false;
      }
    }
    constants_transient_descriptors_used_.emplace_back(
        frame_current_, constants_descriptor_set);
    // Consecutive bindings updated via a single VkWriteDescriptorSet must have
    // identical stage flags, but for the constants they vary.
    for (uint32_t i = 0; i < SpirvShaderTranslator::kConstantBufferCount; ++i) {
      VkWriteDescriptorSet& write_constants =
          write_descriptor_sets[write_descriptor_set_count++];
      write_constants.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      write_constants.pNext = nullptr;
      write_constants.dstSet = constants_descriptor_set;
      write_constants.dstBinding = i;
      write_constants.dstArrayElement = 0;
      write_constants.descriptorCount = 1;
      write_constants.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      write_constants.pImageInfo = nullptr;
      write_constants.pBufferInfo = &current_constant_buffer_infos_[i];
      write_constants.pTexelBufferView = nullptr;
    }
    write_descriptor_set_bits |=
        UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetConstants;
    current_graphics_descriptor_sets_
        [SpirvShaderTranslator::kDescriptorSetConstants] =
            constants_descriptor_set;
  }
  // Vertex shader textures and samplers.
  if (write_vertex_textures) {
    VkWriteDescriptorSet* write_textures =
        write_descriptor_sets.data() + write_descriptor_set_count;
    uint32_t texture_descriptor_set_write_count = WriteTransientTextureBindings(
        true, texture_count_vertex, sampler_count_vertex,
        current_guest_graphics_pipeline_layout_
            ->descriptor_set_layout_textures_vertex_ref(),
        descriptor_write_image_info_.data() + vertex_texture_image_info_offset,
        descriptor_write_image_info_.data() + vertex_sampler_image_info_offset,
        write_textures);
    if (!texture_descriptor_set_write_count) {
      return false;
    }
    write_descriptor_set_count += texture_descriptor_set_write_count;
    write_descriptor_set_bits |=
        UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetTexturesVertex;
    current_graphics_descriptor_sets_
        [SpirvShaderTranslator::kDescriptorSetTexturesVertex] =
            write_textures[0].dstSet;
  }
  // Pixel shader textures and samplers.
  if (write_pixel_textures) {
    VkWriteDescriptorSet* write_textures =
        write_descriptor_sets.data() + write_descriptor_set_count;
    uint32_t texture_descriptor_set_write_count = WriteTransientTextureBindings(
        false, texture_count_pixel, sampler_count_pixel,
        current_guest_graphics_pipeline_layout_
            ->descriptor_set_layout_textures_pixel_ref(),
        descriptor_write_image_info_.data() + pixel_texture_image_info_offset,
        descriptor_write_image_info_.data() + pixel_sampler_image_info_offset,
        write_textures);
    if (!texture_descriptor_set_write_count) {
      return false;
    }
    write_descriptor_set_count += texture_descriptor_set_write_count;
    write_descriptor_set_bits |=
        UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetTexturesPixel;
    current_graphics_descriptor_sets_
        [SpirvShaderTranslator::kDescriptorSetTexturesPixel] =
            write_textures[0].dstSet;
  }
  // Write.
  if (write_descriptor_set_count) {
    dfn.vkUpdateDescriptorSets(device, write_descriptor_set_count,
                               write_descriptor_sets.data(), 0, nullptr);
  }
  // Only make valid if all descriptor sets have been allocated and written
  // successfully.
  current_graphics_descriptor_set_values_up_to_date_ |=
      write_descriptor_set_bits;

  // Bind the new descriptor sets.
  uint32_t descriptor_sets_needed =
      (UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetCount) - 1;
  if (!texture_count_vertex && !sampler_count_vertex) {
    descriptor_sets_needed &=
        ~(UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetTexturesVertex);
  }
  if (!texture_count_pixel && !sampler_count_pixel) {
    descriptor_sets_needed &=
        ~(UINT32_C(1) << SpirvShaderTranslator::kDescriptorSetTexturesPixel);
  }
  uint32_t descriptor_sets_remaining =
      descriptor_sets_needed &
      ~current_graphics_descriptor_sets_bound_up_to_date_;
  uint32_t descriptor_set_index;
  while (
      xe::bit_scan_forward(descriptor_sets_remaining, &descriptor_set_index)) {
    uint32_t descriptor_set_mask_tzcnt =
        xe::tzcnt(~(descriptor_sets_remaining |
                    ((UINT32_C(1) << descriptor_set_index) - 1)));
    // TODO(Triang3l): Bind to compute for memexport emulation without vertex
    // shader memory stores.
    deferred_command_buffer_.CmdVkBindDescriptorSets(
        VK_PIPELINE_BIND_POINT_GRAPHICS,
        current_guest_graphics_pipeline_layout_->GetPipelineLayout(),
        descriptor_set_index, descriptor_set_mask_tzcnt - descriptor_set_index,
        current_graphics_descriptor_sets_ + descriptor_set_index, 0, nullptr);
    if (descriptor_set_mask_tzcnt >= 32) {
      break;
    }
    descriptor_sets_remaining &=
        ~((UINT32_C(1) << descriptor_set_mask_tzcnt) - 1);
  }
  current_graphics_descriptor_sets_bound_up_to_date_ |= descriptor_sets_needed;

  return true;
}

uint32_t VulkanCommandProcessor::WriteTransientTextureBindings(
    bool is_vertex, uint32_t texture_count, uint32_t sampler_count,
    VkDescriptorSetLayout descriptor_set_layout,
    const VkDescriptorImageInfo* texture_image_info,
    const VkDescriptorImageInfo* sampler_image_info,
    VkWriteDescriptorSet* descriptor_set_writes_out) {
  assert_true(frame_open_);
  if (!texture_count && !sampler_count) {
    return 0;
  }
  TextureDescriptorSetLayoutKey texture_descriptor_set_layout_key;
  texture_descriptor_set_layout_key.texture_count = texture_count;
  texture_descriptor_set_layout_key.sampler_count = sampler_count;
  texture_descriptor_set_layout_key.is_vertex = uint32_t(is_vertex);
  VkDescriptorSet texture_descriptor_set;
  auto textures_free_it = texture_transient_descriptor_sets_free_.find(
      texture_descriptor_set_layout_key);
  if (textures_free_it != texture_transient_descriptor_sets_free_.end() &&
      !textures_free_it->second.empty()) {
    texture_descriptor_set = textures_free_it->second.back();
    textures_free_it->second.pop_back();
  } else {
    std::array<VkDescriptorPoolSize, 2> texture_descriptor_counts;
    uint32_t texture_descriptor_counts_count = 0;
    if (texture_count) {
      VkDescriptorPoolSize& texture_descriptor_count =
          texture_descriptor_counts[texture_descriptor_counts_count++];
      texture_descriptor_count.type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      texture_descriptor_count.descriptorCount = texture_count;
    }
    if (sampler_count) {
      VkDescriptorPoolSize& texture_descriptor_count =
          texture_descriptor_counts[texture_descriptor_counts_count++];
      texture_descriptor_count.type = VK_DESCRIPTOR_TYPE_SAMPLER;
      texture_descriptor_count.descriptorCount = sampler_count;
    }
    assert_not_zero(texture_descriptor_counts_count);
    texture_descriptor_set = transient_descriptor_allocator_textures_.Allocate(
        descriptor_set_layout, texture_descriptor_counts.data(),
        texture_descriptor_counts_count);
    if (texture_descriptor_set == VK_NULL_HANDLE) {
      return 0;
    }
  }
  UsedTextureTransientDescriptorSet& used_texture_descriptor_set =
      texture_transient_descriptor_sets_used_.emplace_back();
  used_texture_descriptor_set.frame = frame_current_;
  used_texture_descriptor_set.layout = texture_descriptor_set_layout_key;
  used_texture_descriptor_set.set = texture_descriptor_set;
  uint32_t descriptor_set_write_count = 0;
  if (texture_count) {
    VkWriteDescriptorSet& descriptor_set_write =
        descriptor_set_writes_out[descriptor_set_write_count++];
    descriptor_set_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    descriptor_set_write.pNext = nullptr;
    descriptor_set_write.dstSet = texture_descriptor_set;
    descriptor_set_write.dstBinding = 0;
    descriptor_set_write.dstArrayElement = 0;
    descriptor_set_write.descriptorCount = texture_count;
    descriptor_set_write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    descriptor_set_write.pImageInfo = texture_image_info;
    descriptor_set_write.pBufferInfo = nullptr;
    descriptor_set_write.pTexelBufferView = nullptr;
  }
  if (sampler_count) {
    VkWriteDescriptorSet& descriptor_set_write =
        descriptor_set_writes_out[descriptor_set_write_count++];
    descriptor_set_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    descriptor_set_write.pNext = nullptr;
    descriptor_set_write.dstSet = texture_descriptor_set;
    descriptor_set_write.dstBinding = texture_count;
    descriptor_set_write.dstArrayElement = 0;
    descriptor_set_write.descriptorCount = sampler_count;
    descriptor_set_write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    descriptor_set_write.pImageInfo = sampler_image_info;
    descriptor_set_write.pBufferInfo = nullptr;
    descriptor_set_write.pTexelBufferView = nullptr;
  }
  assert_not_zero(descriptor_set_write_count);
  return descriptor_set_write_count;
}

}  // namespace vulkan
}  // namespace gpu
}  // namespace xe
