/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_COMMAND_PROCESSOR_H_
#define XENIA_GPU_COMMAND_PROCESSOR_H_

#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <vector>

#include "xenia/base/cvar.h"  // XeniaDestiny (DP-1)
#include "xenia/base/ring_buffer.h"
#include "xenia/base/threading.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/trace_writer.h"
#include "xenia/gpu/xenos.h"
#include "xenia/kernel/xthread.h"
#include "xenia/memory.h"
#include "xenia/ui/presenter.h"

// XeniaDestiny (DP-1): bulk register writes (CommandProcessor::WriteRegisterRange).
DECLARE_bool(xdr_register_bulk);
// XeniaDestiny (DP-2): Vulkan deferred command replay on its own thread.
DECLARE_bool(xdr_replay_thread);

namespace xe {

class ByteStream;

namespace gpu {

class GraphicsSystem;
class Shader;

// XeniaDestiny: viz query (conditional survey) / ZPD / resolve diagnostics and
// runtime GPU controls. Read from the env at start (XDR_VIZ, XDR_ZPD_HOST,
// XDR_RESOLVE_READBACK, XDR_RESOLVE_READBACK_ASYNC) and, checked twice a
// second, from the control file $XDR_DUMP_DIR/xdr_gpu.ctl (key=value lines)
// when it changed:
//   viz=<mode>  0 (default) upstream: every predicated draw is drawn; 1 skip
//               every predicated draw (diagnostic); 2 host occlusion queries,
//               the last resolved answer per viz ID; 3 host queries, waiting
//               for the GPU at the first predicated draw (exact, ~1-2 fps).
//   zpdq=<n>    EVENT_WRITE_ZPD sample counts: 0 upstream fake count; 1
//               (default) host occlusion queries over the draws between begin
//               and end, the guest's end structure keeps D3D's pending
//               sentinel until the GPU result is written (async); 2 waits.
//   zpd=<n>     the fake count (query_occlusion_fake_sample_count).
//   rbk=<bytes> CPU readback of resolves up to that size (default 16384, 0
//               off); rbka=<0|1> synchronous / async (default async).
//   diag=<n>    per-draw / resolve / query log of the next n frames.
//   psdepth=<0|1> vtxclamp=<0|1> vtxkill=<0|1> vtxdiag=<n>  see below.
struct XdrGpuState {
  // XeniaDestiny: ctl trace=1 - one GPU frame trace (.xtr, Xenia's trace
  // format) into <XDR_DUMP_DIR>/gputrace at the next swap (diagnostic).
  uint32_t trace_request = 0;
  // XeniaDestiny: ctl scalediag=<frames> - per draw / resolve lines for draw
  // resolution scaling (render target extent, viewport, scissor, textures and
  // whether they are resolution-scaled), capped (diagnostic).
  uint32_t scale_diag_frames = 0;
  // XeniaDestiny: ctl sbdump=<guest address> - the next resolve whose written
  // range contains it is read back (scaled bytes when scaled) into
  // <XDR_DUMP_DIR>/sbdump_<address>.bin (diagnostic, synchronous, one shot).
  uint32_t sb_dump_address = 0;
  // XeniaDestiny: ctl sblen=<bytes> - sbdump only a resolve of exactly this
  // written length (0 = any).
  uint32_t sb_dump_length = 0;
  // XeniaDestiny: ctl sbskip=<n> - sbdump skips the first n matching resolves
  // (a range resolved several times per frame: the n-th one), then dumps.
  uint32_t sb_dump_skip = 0;
  // XeniaDestiny: ctl psconst=<pixel shader hash, low 32 bits> - the pixel
  // shader float constants c0-c31 / c240-c255 and fetch constants 0-7 of
  // the next ps_const_draws (default 1) draws with that shader (diagnostic).
  uint64_t ps_const = 0;
  uint32_t ps_const_draws = 0;
  // Set by a psconst match: the scalediag line of that draw is logged too.
  bool ps_const_sd = false;
  // XeniaDestiny: ctl volunscaled=<0|1> (default 1; 0 = upstream): resolves
  // to 3D / array destinations are kept unscaled (read back, reduced to the
  // top-left host texel, written to guest memory and the shared memory copy
  // invalidated; E1's d1e569f96) and 3D textures are never resolution-
  // scaled. Destiny's colour-grading LUT is then a 1x volume a frame or two
  // late; scaled, its doubled entries (pg_int_rows) drew rings in smooth
  // gradients, and without pg_int_rows its odd entries were half a texel
  // off (cyan highlights, over-bright picture; FINDINGS X605).
  uint32_t vol_unscaled = 1;
  // XeniaDestiny: integer PsParamGen position (SpirvShaderTranslator
  // param_gen_integer), with draw resolution scaling, for draws whose
  // scissor is at most this many guest rows tall into render targets at
  // most 320 guest pixels wide (env XDR_PGINT at boot, ctl pgint; default
  // 32 = Destiny's LUT strip / slices and luminance strips; 0 = off).
  uint32_t pg_int_rows = 32;
  // XeniaDestiny: ctl xferskip=<mask> - skip render target ownership transfers
  // whose TransferMode index bit is set (diagnostic bisection, scaled only).
  uint32_t xfer_skip_mask = 0;
  // XeniaDestiny (E4, NOTES_E4.md): ctl xferfill=<0|1> (default 1; 0 =
  // upstream). With draw resolution scaling, a render target ownership
  // transfer between color and depth / stencil (40-sample columns swapped)
  // reads the source's uncovered half-pixel-offset gap (host column 0 / row 0
  // of a 1x-MSAA source) from the first covered host pixel instead. Destiny
  // restores its depth through a color alias of the depth EDRAM (PS
  // 5A85A043); the swap moved the gap column to guest x = 40, where the water
  // and cloud passes then failed the depth test: the 1-pixel line at 2x.
  uint32_t xfer_fill = 1;
  // XeniaDestiny: ctl edramdump=<guest address> - after the next resolve whose
  // written range contains it, the whole host EDRAM buffer (scaled) into
  // <XDR_DUMP_DIR>/edram_<address>.bin (diagnostic, one shot).
  uint32_t edram_dump_address = 0;
  uint32_t scale_diag_lines = 0;
  uint32_t viz_mode = 0;
  // Host-counted ZPD (EVENT_WRITE_ZPD) sample counts instead of the fake.
  uint32_t zpd_host = 0;
  uint32_t resolve_readback_max = 0;
  // Resolve readback mode: 0 = synchronous (waits for the GPU), 1 = async
  // (copied to the guest once the submission completes, no wait).
  uint32_t resolve_readback_async = 1;
  uint32_t diag_frames_left = 0;
  // XeniaDestiny: draw bisection (diagnostic): skip draws [skip_from, skip_to)
  // of every frame, and / or draws whose pixel shader hash is skip_ps.
  uint32_t skip_from = 0, skip_to = 0, draw_index = 0;
  uint64_t skip_ps = 0;
  // XeniaDestiny: graphics pipeline review (2026-10-07). Live-switchable
  // (ctl keys psdepth / vtxclamp / vtxdiag; env XDR_PS_DEPTH / XDR_VTX_CLAMP /
  // XDR_VTXDIAG at boot):
  //   ps_depth   1 = pixel shader oDepth reaches the host depth buffer
  //              (0 = upstream: the oDepth write is dropped and the rasterized
  //              Z of the primitive is written instead).
  //   vtx_clamp  1 = vertex index & 0xFFFFFF and clamped to VGT_MIN/MAX_VTX_INDX
  //              like the guest GPU and the DXBC translator (0 = upstream).
  //   vtx_diag   >0 = vertex fetch range diagnostic, cap of detail lines.
  //   vtx_kill   1 = the vertex shader's kill flag (oPts.z) kills the primitive
  //              like the guest GPU and the DXBC translator (0 = upstream:
  //              ignored, the vertex is drawn where the shader left it).
  //              Default 1 (engineer, 2026-10-07: guest semantics; the
  //              geometry shader key carries the cull distance too).
  uint32_t ps_depth = 1, vtx_clamp = 1, vtx_diag = 0, vtx_kill = 1;
  // XeniaDestiny: GFX-V vsdiag (2026-10-13). ctl key vsdiag=<vertex shader
  // ucode hash, hex> (0 = off, the default; env XDR_VSDIAG at boot). For the
  // draws of that vertex shader, the first 48 after each set (vs_diag_draws
  // counts them): vertex and texture fetch constants, the float constants,
  // and for float16 vertex-shader textures the count of exponent-31 texels.
  // Costs one compare per draw while off. Logs `XDR: vsdiag`.
  uint64_t vs_diag = 0;
  uint32_t vs_diag_draws = 0;
  // XeniaDestiny: vsdiag_c=<lo>-<hi> (PT2-D round 3): with vsdiag set, every float
  // constant in the range is printed for those draws (used or not).
  bool vs_diag_c_on = false;
  uint32_t vs_diag_c_lo = 0, vs_diag_c_hi = 0;
  // XeniaDestiny: wwatch=<guest addr>[,<len>] arms the write watch (cpu/xdr_wwatch.h);
  // wwatch_n=<max hits> caps it.
  uint32_t wwatch_max = 64;
  // XeniaDestiny: GFX-V drawmap=<frames> (ctl key): a line per draw of the next
  // frames (draw index, vertex / pixel shader hash), capped at 2000 lines.
  uint32_t draw_map_frames = 0, draw_map_lines = 0;
  uint64_t frame = 0;
  // Counters since the last periodic stats line.
  uint64_t viz_begin = 0, survey_draws = 0, survey_killed = 0,
           predicated_draws = 0, predicated_skipped = 0,
           predicated_visible = 0, zpd_events = 0, zpd_end = 0,
           resolves = 0, resolves_read_back = 0, resolve_bytes_read_back = 0,
           memexport_draws = 0, host_queries = 0;
};
XdrGpuState& XdrGpu();

struct SwapState {
  // Lock must be held when changing data in this structure.
  std::mutex mutex;
  // Dimensions of the framebuffer textures. Should match window size.
  uint32_t width = 0;
  uint32_t height = 0;
  // Current front buffer, being drawn to the screen.
  uintptr_t front_buffer_texture = 0;
  // Current back buffer, being updated by the CP.
  uintptr_t back_buffer_texture = 0;
  // Backend data
  void* backend_data = nullptr;
  // Whether the back buffer is dirty and a swap is pending.
  bool pending = false;
};

enum class SwapMode {
  kNormal,
  kIgnored,
};

enum class GammaRampType {
  kUnknown = 0,
  kTable,
  kPWL,
};

class CommandProcessor {
 public:
  enum class SwapPostEffect {
    kNone,
    kFxaa,
    kFxaaExtreme,
  };

  CommandProcessor(GraphicsSystem* graphics_system,
                   kernel::KernelState* kernel_state);
  virtual ~CommandProcessor();

  uint32_t counter() const { return counter_; }
  void increment_counter() { counter_++; }

  Shader* active_vertex_shader() const { return active_vertex_shader_; }
  Shader* active_pixel_shader() const { return active_pixel_shader_; }

  virtual bool Initialize();
  virtual void Shutdown();

  void CallInThread(std::function<void()> fn);

  virtual void ClearCaches();

  // "Desired" is for the external thread managing the post-processing effect.
  SwapPostEffect GetDesiredSwapPostEffect() const {
    return swap_post_effect_desired_;
  }
  void SetDesiredSwapPostEffect(SwapPostEffect swap_post_effect);
  // Implementations must not make assumptions that the front buffer will
  // necessarily be a resolve destination - it may be a texture generated by any
  // means like written to by the CPU or loaded from a file (the disclaimer
  // screen right in the beginning of 4D530AA4 is not a resolved render target,
  // for instance).
  virtual void IssueSwap(uint32_t frontbuffer_ptr, uint32_t frontbuffer_width,
                         uint32_t frontbuffer_height) = 0;

  // May be called not only from the command processor thread when the command
  // processor is paused, and the termination of this function may be explicitly
  // awaited.
  virtual void InitializeShaderStorage(const std::filesystem::path& cache_root,
                                       uint32_t title_id, bool blocking);

  virtual void RequestFrameTrace(const std::filesystem::path& root_path);
  virtual void BeginTracing(const std::filesystem::path& root_path);
  virtual void EndTracing();

  virtual void TracePlaybackWroteMemory(uint32_t base_ptr, uint32_t length) = 0;

  void RestoreRegisters(uint32_t first_register,
                        const uint32_t* register_values,
                        uint32_t register_count, bool execute_callbacks);
  void RestoreGammaRamp(
      const reg::DC_LUT_30_COLOR* new_gamma_ramp_256_entry_table,
      const reg::DC_LUT_PWL_DATA* new_gamma_ramp_pwl_rgb,
      uint32_t new_gamma_ramp_rw_component);
  virtual void RestoreEdramSnapshot(const void* snapshot) = 0;

  void InitializeRingBuffer(uint32_t ptr, uint32_t size_log2);
  void EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2);

  void UpdateWritePointer(uint32_t value);

  void ExecutePacket(uint32_t ptr, uint32_t count);

  bool is_paused() const { return paused_; }
  void Pause();
  void Resume();

  bool Save(ByteStream* stream);
  bool Restore(ByteStream* stream);

 protected:
  struct IndexBufferInfo {
    xenos::IndexFormat format = xenos::IndexFormat::kInt16;
    xenos::Endian endianness = xenos::Endian::kNone;
    uint32_t count = 0;
    uint32_t guest_base = 0;
    size_t length = 0;
  };

  void WorkerThreadMain();
  virtual bool SetupContext() = 0;
  virtual void ShutdownContext() = 0;

  virtual void WriteRegister(uint32_t index, uint32_t value);
  // XeniaDestiny (DP-1, research/perf/NOTES_DP.md): consecutive register
  // writes (type-0 packets, SET_CONSTANT, LOAD_ALU_CONSTANT), values in host
  // byte order. The base writes them one by one through WriteRegister, as
  // upstream did; a backend may store a range in bulk when no register in it
  // has a side effect in the base (XdrRegisterRangeIsPlain).
  virtual void WriteRegisterRange(uint32_t first, const uint32_t* values,
                                  uint32_t count);
  void WriteRegisterRangeFromRing(RingBuffer* reader, uint32_t first,
                                  uint32_t count);
  void WriteRegisterRangeFromGuest(uint32_t guest_address, uint32_t first,
                                   uint32_t count);
  static bool XdrRegisterRangeIsPlain(uint32_t first, uint32_t end);
  void XdrStoreRegisterRange(uint32_t first, const uint32_t* values,
                             uint32_t count);

  const reg::DC_LUT_30_COLOR* gamma_ramp_256_entry_table() const {
    return gamma_ramp_256_entry_table_;
  }
  const reg::DC_LUT_PWL_DATA* gamma_ramp_pwl_rgb() const {
    return gamma_ramp_pwl_rgb_[0];
  }
  virtual void OnGammaRamp256EntryTableValueWritten() {}
  virtual void OnGammaRampPWLValueWritten() {}

  virtual void MakeCoherent();
  virtual void PrepareForWait();
  virtual void ReturnFromWait();

  uint32_t ExecutePrimaryBuffer(uint32_t start_index, uint32_t end_index);
  virtual void OnPrimaryBufferEnd() {}
  void ExecuteIndirectBuffer(uint32_t ptr, uint32_t length);
  bool ExecutePacket(RingBuffer* reader);
  bool ExecutePacketType0(RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType1(RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType2(RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType3(RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType3_ME_INIT(RingBuffer* reader, uint32_t packet,
                                  uint32_t count);
  bool ExecutePacketType3_NOP(RingBuffer* reader, uint32_t packet,
                              uint32_t count);
  bool ExecutePacketType3_INTERRUPT(RingBuffer* reader, uint32_t packet,
                                    uint32_t count);
  bool ExecutePacketType3_XE_SWAP(RingBuffer* reader, uint32_t packet,
                                  uint32_t count);
  bool ExecutePacketType3_INDIRECT_BUFFER(RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  bool ExecutePacketType3_WAIT_REG_MEM(RingBuffer* reader, uint32_t packet,
                                       uint32_t count);
  bool ExecutePacketType3_REG_RMW(RingBuffer* reader, uint32_t packet,
                                  uint32_t count);
  bool ExecutePacketType3_REG_TO_MEM(RingBuffer* reader, uint32_t packet,
                                     uint32_t count);
  bool ExecutePacketType3_MEM_WRITE(RingBuffer* reader, uint32_t packet,
                                    uint32_t count);
  bool ExecutePacketType3_COND_WRITE(RingBuffer* reader, uint32_t packet,
                                     uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE(RingBuffer* reader, uint32_t packet,
                                      uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE_SHD(RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE_EXT(RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE_ZPD(RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  bool ExecutePacketType3Draw(RingBuffer* reader, uint32_t packet,
                              const char* opcode_name,
                              uint32_t viz_query_condition,
                              uint32_t count_remaining);
  bool ExecutePacketType3_DRAW_INDX(RingBuffer* reader, uint32_t packet,
                                    uint32_t count);
  bool ExecutePacketType3_DRAW_INDX_2(RingBuffer* reader, uint32_t packet,
                                      uint32_t count);
  bool ExecutePacketType3_SET_CONSTANT(RingBuffer* reader, uint32_t packet,
                                       uint32_t count);
  bool ExecutePacketType3_SET_CONSTANT2(RingBuffer* reader, uint32_t packet,
                                        uint32_t count);
  bool ExecutePacketType3_LOAD_ALU_CONSTANT(RingBuffer* reader, uint32_t packet,
                                            uint32_t count);
  bool ExecutePacketType3_SET_SHADER_CONSTANTS(RingBuffer* reader,
                                               uint32_t packet, uint32_t count);
  bool ExecutePacketType3_IM_LOAD(RingBuffer* reader, uint32_t packet,
                                  uint32_t count);
  bool ExecutePacketType3_IM_LOAD_IMMEDIATE(RingBuffer* reader,

                                            uint32_t packet, uint32_t count);
  bool ExecutePacketType3_INVALIDATE_STATE(RingBuffer* reader, uint32_t packet,
                                           uint32_t count);
  bool ExecutePacketType3_VIZ_QUERY(RingBuffer* reader, uint32_t packet,
                                    uint32_t count);

  virtual Shader* LoadShader(xenos::ShaderType shader_type,
                             uint32_t guest_address,
                             const uint32_t* host_address,
                             uint32_t dword_count) = 0;

  virtual bool IssueDraw(xenos::PrimitiveType prim_type, uint32_t index_count,
                         IndexBufferInfo* index_buffer_info,
                         bool major_mode_explicit) = 0;
  virtual bool IssueCopy() = 0;

  // XeniaDestiny: host occlusion queries for Xenos viz queries (XdrGpu
  // viz_mode 2). The backend counts the samples of the survey draws issued
  // between Begin and End and answers XdrVizQueryVisible for a predicated
  // draw. Backends without support keep the upstream behaviour (visible).
  virtual bool XdrVizSupported() const { return false; }
  virtual void XdrVizBegin(uint32_t id) {}
  virtual void XdrVizEnd(uint32_t id) {}
  // Returns false if the draw must be skipped.
  virtual bool XdrVizPredicate(uint32_t id) { return true; }
  // ZPD: returns true if the backend handled the event (wrote the counts).
  virtual bool XdrZpdEvent(uint32_t address, bool is_end) { return false; }
  // Called while the command processor idles (non-blocking result pickup).
  virtual void XdrIdlePoll() {}
  // True while a survey draw is being issued by the base class.
  bool xdr_viz_survey_draw_ = false;
  uint32_t xdr_viz_survey_id_ = 0;

  // "Actual" is for the command processor thread, to be read by the
  // implementations.
  SwapPostEffect GetActualSwapPostEffect() const {
    return swap_post_effect_actual_;
  }

  virtual void InitializeTrace();

  Memory* memory_ = nullptr;
  kernel::KernelState* kernel_state_ = nullptr;
  GraphicsSystem* graphics_system_ = nullptr;
  RegisterFile* register_file_ = nullptr;

  TraceWriter trace_writer_;
  enum class TraceState {
    kDisabled,
    kStreaming,
    kSingleFrame,
  };
  TraceState trace_state_ = TraceState::kDisabled;
  std::filesystem::path trace_stream_path_;
  std::filesystem::path trace_frame_path_;

  std::atomic<bool> worker_running_;
  kernel::object_ref<kernel::XHostThread> worker_thread_;

  std::queue<std::function<void()>> pending_fns_;

  // MicroEngine binary from PM4_ME_INIT
  std::vector<uint32_t> me_bin_;

  uint32_t counter_ = 0;

  uint32_t primary_buffer_ptr_ = 0;
  uint32_t primary_buffer_size_ = 0;

  uint32_t read_ptr_index_ = 0;
  uint32_t read_ptr_update_freq_ = 0;
  uint32_t read_ptr_writeback_ptr_ = 0;

  std::unique_ptr<xe::threading::Event> write_ptr_index_event_;
  std::atomic<uint32_t> write_ptr_index_;

  uint64_t bin_select_ = 0xFFFFFFFFull;
  uint64_t bin_mask_ = 0xFFFFFFFFull;

  Shader* active_vertex_shader_ = nullptr;
  Shader* active_pixel_shader_ = nullptr;

  bool paused_ = false;

  // By default (such as for tools), post-processing is disabled.
  // "Desired" is for the external thread managing the post-processing effect.
  SwapPostEffect swap_post_effect_desired_ = SwapPostEffect::kNone;
  SwapPostEffect swap_post_effect_actual_ = SwapPostEffect::kNone;

 private:
  reg::DC_LUT_30_COLOR gamma_ramp_256_entry_table_[256] = {};
  reg::DC_LUT_PWL_DATA gamma_ramp_pwl_rgb_[128][3] = {};
  uint32_t gamma_ramp_rw_component_ = 0;
};

}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_COMMAND_PROCESSOR_H_
