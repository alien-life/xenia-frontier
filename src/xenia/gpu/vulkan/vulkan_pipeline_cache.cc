/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/vulkan/vulkan_pipeline_cache.h"

#include "xenia/gpu/command_processor.h"  // XeniaDestiny: XdrGpu()

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/assert.h"
#include "xenia/base/byte_order.h"
#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/platform.h"
#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#else
#include <sched.h>
#endif
#include "xenia/base/profiling.h"
#include "xenia/base/string.h"
#include "xenia/base/string_buffer.h"
#include "xenia/base/threading.h"
#include "xenia/base/xxhash.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/spirv_builder.h"
#include "xenia/gpu/spirv_shader_translator.h"
#include "xenia/gpu/vulkan/vulkan_command_processor.h"
#include "xenia/gpu/vulkan/vulkan_shader.h"
#include "xenia/gpu/vulkan/xdr_frame_stats.h"  // XeniaDestiny
#include "xenia/gpu/xdr_shader_intake.h"  // XeniaDestiny
#include "xenia/gpu/xdr_shader_sightings.h"  // XeniaDestiny
#include "xenia/gpu/xenos.h"
#include "xenia/ui/vulkan/vulkan_util.h"

// XeniaDestiny: as d3d12_pipeline_creation_threads.
DEFINE_int32(
    vulkan_pipeline_creation_threads, -1,
    "Number of threads used for graphics pipeline creation. -1 to calculate "
    "automatically (75% of logical CPU cores), a positive number to specify "
    "the number of threads explicitly (up to the number of logical CPU cores), "
    "0 to create each pipeline on the GPU command processor thread when a draw "
    "first needs it.",
    "Vulkan");
// XeniaDestiny (PLAN_LAUNCHER, the fresh player's stutter): how long the end of a submission waits for the pipelines its draws
// queued. -1 = until all are created (the draws never miss a pipeline: a hitch while they compile); N >= 0 = at most N ms, then
// the submission is executed and the draws whose pipeline is not created yet are skipped (the object is missing for a frame or
// two instead of the frame stalling).
// XeniaDestiny (PLAN_LAUNCHER, the fresh player's stutter): shaders a draw needs are translated on the creation threads after the
// submission has spent vulkan_async_shader_budget_ms translating in place; until then the draw is skipped (memexport draws, which
// write guest memory, are always translated in place).
DEFINE_bool(vulkan_async_shaders, false,
            "Translate shaders on the pipeline creation threads when a "
            "submission's in-place translation budget is used up, skipping the "
            "draws that need them until they are ready (no hitch, brief "
            "pop-in).",
            "Vulkan");
DEFINE_int32(vulkan_async_shader_budget_ms, 2,
             "With vulkan_async_shaders: milliseconds of shader translation a "
             "submission does in place before handing the rest to the "
             "creation threads.",
             "Vulkan");
DEFINE_int32(
    vulkan_pipeline_wait_ms, -1,
    "Maximum time in milliseconds the end of a submission waits for pipelines "
    "still being created; -1 to wait until all are created, 0 or more to skip "
    "the draws whose pipeline is not ready by then (no hitch, brief pop-in).",
    "Vulkan");

DEFINE_string(xdr_pipeline_use_log, "",
              "XeniaDestiny: file with one line per pipeline description the "
              "first time a draw binds it: <ms since boot>\t<swap>\t<description hash>\t<created ahead 0|1>. Empty = off.",
              "Vulkan");
DEFINE_string(
    vulkan_pipeline_hints, "",
    "XeniaDestiny: path of an .xpso-format file (the shader store's pipeline "
    "description format) of pipelines to create ahead: when a shader is first "
    "loaded, every hinted pipeline whose other shader is loaded too is "
    "translated and created on the creation threads before a draw needs it. "
    "Empty = off.",
    "Vulkan");

namespace xe {
namespace gpu {
namespace vulkan {

// XeniaDestiny (SC-B): CPUs in this process's affinity mask (0 = unknown -> no limit).
static uint32_t XdrAffinityCpuCount() {
#if XE_PLATFORM_WIN32
  DWORD_PTR process_mask = 0, system_mask = 0;
  if (GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask) &&
      process_mask) {
    uint32_t n = 0;
    for (; process_mask; process_mask &= process_mask - 1) {
      ++n;
    }
    return n;
  }
  return UINT32_MAX;
#else
  cpu_set_t set;
  CPU_ZERO(&set);
  if (sched_getaffinity(0, sizeof(set), &set) == 0) {
    int n = CPU_COUNT(&set);
    if (n > 0) {
      return uint32_t(n);
    }
  }
  return UINT32_MAX;
#endif
}

VulkanPipelineCache::VulkanPipelineCache(
    VulkanCommandProcessor& command_processor,
    const RegisterFile& register_file,
    VulkanRenderTargetCache& render_target_cache,
    VkShaderStageFlags guest_shader_vertex_stages)
    : command_processor_(command_processor),
      register_file_(register_file),
      render_target_cache_(render_target_cache),
      guest_shader_vertex_stages_(guest_shader_vertex_stages) {}

VulkanPipelineCache::~VulkanPipelineCache() { Shutdown(); }

bool VulkanPipelineCache::Initialize() {
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();

  bool edram_fragment_shader_interlock =
      render_target_cache_.GetPath() ==
      RenderTargetCache::Path::kPixelShaderInterlock;

  shader_translator_ = std::make_unique<SpirvShaderTranslator>(
      SpirvShaderTranslator::Features(vulkan_device),
      render_target_cache_.msaa_2x_attachments_supported(),
      render_target_cache_.msaa_2x_no_attachments_supported(),
      edram_fragment_shader_interlock,
      render_target_cache_.draw_resolution_scale_x(),
      render_target_cache_.draw_resolution_scale_y());

  if (edram_fragment_shader_interlock) {
    std::vector<uint8_t> depth_only_fragment_shader_code =
        shader_translator_->CreateDepthOnlyFragmentShader();
    depth_only_fragment_shader_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device,
        reinterpret_cast<const uint32_t*>(
            depth_only_fragment_shader_code.data()),
        depth_only_fragment_shader_code.size());
    if (depth_only_fragment_shader_ == VK_NULL_HANDLE) {
      XELOGE(
          "VulkanPipelineCache: Failed to create the depth/stencil-only "
          "fragment shader for the fragment shader interlock render backend "
          "implementation");
      return false;
    }
  }

  // XeniaDestiny: pipeline creation threads, as in the Direct3D 12 backend.
  creation_threads_busy_ = 0;
  creation_completion_event_ =
      xe::threading::Event::CreateManualResetEvent(true);
  assert_not_null(creation_completion_event_);
  creation_completion_set_event_ = false;
  creation_threads_shutdown_from_ = SIZE_MAX;
  creation_queued_in_submission_ = 0;
  if (cvars::vulkan_pipeline_creation_threads != 0) {
    uint32_t logical_processor_count = xe::threading::logical_processor_count();
    if (!logical_processor_count) {
      // Pick some reasonable amount if couldn't determine the number of cores.
      logical_processor_count = 6;
    }
    // XeniaDestiny (SC-B): the CPUs this process may run on (lanes pin 4).
    logical_processor_count =
        std::min(logical_processor_count, XdrAffinityCpuCount());
    size_t creation_thread_count;
    if (cvars::vulkan_pipeline_creation_threads < 0) {
      creation_thread_count =
          std::max(logical_processor_count * 3 / 4, uint32_t(1));
    } else {
      creation_thread_count =
          std::min(uint32_t(cvars::vulkan_pipeline_creation_threads),
                   logical_processor_count);
    }
    for (size_t i = 0; i < creation_thread_count; ++i) {
      std::unique_ptr<xe::threading::Thread> creation_thread =
          xe::threading::Thread::Create({}, [this, i]() { CreationThread(i); });
      assert_not_null(creation_thread);
      creation_thread->set_name("Vulkan Pipelines");
      // XeniaDestiny: with the bounded wait / async shaders the game keeps
      // running while a backlog is created - the guest's threads must win.
      if (cvars::vulkan_pipeline_wait_ms >= 0 || cvars::vulkan_async_shaders) {
        creation_thread->set_priority(xe::threading::ThreadPriority::kBelowNormal);
      }
      creation_threads_.push_back(std::move(creation_thread));
    }
  }
  xdr_hint_cap_ = creation_threads_.size() > 1 ? creation_threads_.size() - 1 : 1;
  XELOGI("XDR: pipelines: {} creation threads", creation_threads_.size());

  return true;
}

void VulkanPipelineCache::Shutdown() {
  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // XeniaDestiny: shut down the creation threads before destroying the
  // pipelines since they may be creating them (the queue is dropped).
  if (!creation_threads_.empty()) {
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      creation_threads_shutdown_from_ = 0;
    }
    creation_request_cond_.notify_all();
    for (size_t i = 0; i < creation_threads_.size(); ++i) {
      xe::threading::Wait(creation_threads_[i].get(), false);
    }
    creation_threads_.clear();
  }
  creation_queue_.clear();
  translation_queue_.clear();
  translation_pending_.clear();
  xdr_hint_creation_queue_.clear();
  xdr_hint_translation_queue_.clear();
  xdr_hint_jobs_.clear();
  xdr_hint_candidates_.clear();
  XdrLogCounters(true);
  creation_completion_event_.reset();

  // XeniaDestiny: stop the storage writer before the shaders it may be writing
  // are destroyed.
  ShutdownShaderStorage();

  // Destroy all pipelines.
  last_pipeline_ = nullptr;
  for (const auto& pipeline_pair : pipelines_) {
    if (pipeline_pair.second.pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, pipeline_pair.second.pipeline, nullptr);
    }
  }
  pipelines_.clear();

  // Destroy all internal shaders.
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         depth_only_fragment_shader_);
  for (const auto& geometry_shader_pair : geometry_shaders_) {
    if (geometry_shader_pair.second != VK_NULL_HANDLE) {
      dfn.vkDestroyShaderModule(device, geometry_shader_pair.second, nullptr);
    }
  }
  geometry_shaders_.clear();

  // Destroy all translated shaders.
  for (auto it : shaders_) {
    delete it.second;
  }
  shaders_.clear();
  texture_binding_layout_map_.clear();
  texture_binding_layouts_.clear();

  // Shut down shader translation.
  shader_translator_.reset();
}

VulkanShader* VulkanPipelineCache::LoadShader(xenos::ShaderType shader_type,
                                              const uint32_t* host_address,
                                              uint32_t dword_count,
                                              uint32_t xdr_guest_address) {
  // Hash the input memory and lookup the shader.
  return LoadShader(shader_type, host_address, dword_count,
                    XXH3_64bits(host_address, dword_count * sizeof(uint32_t)),
                    xdr_guest_address);
}

VulkanShader* VulkanPipelineCache::LoadShader(xenos::ShaderType shader_type,
                                              const uint32_t* host_address,
                                              uint32_t dword_count,
                                              uint64_t data_hash,
                                              uint32_t xdr_guest_address) {
  auto it = shaders_.find(data_hash);
  if (it != shaders_.end()) {
    // Shader has been previously loaded.
    return it->second;
  }
  // Always create the shader and stash it away.
  // We need to track it even if it fails translation so we know not to try
  // again.
  VulkanShader* shader =
      new VulkanShader(command_processor_.GetVulkanDevice(), shader_type,
                       data_hash, host_address, dword_count);
  shaders_.emplace(data_hash, shader);
  if (xdr_guest_address) {
    // XeniaDestiny: XDR_SHADER_SIGHTINGS (first draw-time load of this hash).
    xdr_sightings::Record(shader_type == xenos::ShaderType::kPixel, data_hash,
                          xdr_guest_address, dword_count);
  }
  if (xdr_hints_active_ && xdr_expand_hints_) {
    XdrOnShaderLoaded(*shader);
  }
  return shader;
}

SpirvShaderTranslator::Modification
VulkanPipelineCache::GetCurrentVertexShaderModification(
    const Shader& shader, Shader::HostVertexShaderType host_vertex_shader_type,
    uint32_t interpolator_mask, bool ps_param_gen_used) const {
  assert_true(shader.type() == xenos::ShaderType::kVertex);
  assert_true(shader.is_ucode_analyzed());
  const auto& regs = register_file_;

  auto sq_program_cntl = regs.Get<reg::SQ_PROGRAM_CNTL>();

  SpirvShaderTranslator::Modification modification(
      shader_translator_->GetDefaultVertexShaderModification(
          shader.GetDynamicAddressableRegisterCount(
              regs.Get<reg::SQ_PROGRAM_CNTL>().vs_num_reg),
          host_vertex_shader_type));

  modification.vertex.interpolator_mask = interpolator_mask;

  if (host_vertex_shader_type ==
      Shader::HostVertexShaderType::kPointListAsTriangleStrip) {
    modification.vertex.output_point_parameters = uint32_t(ps_param_gen_used);
  } else {
    modification.vertex.output_point_parameters =
        uint32_t((shader.writes_point_size_edge_flag_kill_vertex() & 0b001) &&
                 regs.Get<reg::VGT_DRAW_INITIATOR>().prim_type ==
                     xenos::PrimitiveType::kPointList);
  }

  return modification;
}

SpirvShaderTranslator::Modification
VulkanPipelineCache::GetCurrentPixelShaderModification(
    const Shader& shader, uint32_t interpolator_mask,
    uint32_t param_gen_pos) const {
  assert_true(shader.type() == xenos::ShaderType::kPixel);
  assert_true(shader.is_ucode_analyzed());
  const auto& regs = register_file_;

  SpirvShaderTranslator::Modification modification(
      shader_translator_->GetDefaultPixelShaderModification(
          shader.GetDynamicAddressableRegisterCount(
              regs.Get<reg::SQ_PROGRAM_CNTL>().ps_num_reg)));

  modification.pixel.interpolator_mask = interpolator_mask;
  modification.pixel.interpolators_centroid =
      interpolator_mask &
      ~xenos::GetInterpolatorSamplingPattern(
          regs.Get<reg::RB_SURFACE_INFO>().msaa_samples,
          regs.Get<reg::SQ_CONTEXT_MISC>().sc_sample_cntl,
          regs.Get<reg::SQ_INTERPOLATOR_CNTL>().sampling_pattern);

  if (param_gen_pos < xenos::kMaxInterpolators) {
    modification.pixel.param_gen_enable = 1;
    modification.pixel.param_gen_interpolator = param_gen_pos;
    modification.pixel.param_gen_point =
        uint32_t(regs.Get<reg::VGT_DRAW_INITIATOR>().prim_type ==
                 xenos::PrimitiveType::kPointList);
    // XeniaDestiny: integer PsParamGen position, with draw resolution
    // scaling, for strip-shaped draws - a scissor at most XdrGpu().pg_int_rows
    // guest rows tall (env XDR_PGINT, ctl pgint, default 32; 0 = off) into a
    // render target at most 320 guest pixels wide: Destiny's colour-grading
    // LUT (a 256x16 strip, 16x16 slices) and luminance strips. Not the bloom
    // levels (39+ rows): with an integer position their host texels repeat
    // the guest texel and the passes upsampling them draw steps (rings in the
    // sun's glow, run 20261014T170941Z-e3-s3a). See param_gen_integer.
    uint32_t pg_int_rows = XdrGpu().pg_int_rows;
    if (pg_int_rows && (render_target_cache_.draw_resolution_scale_x() > 1 ||
                        render_target_cache_.draw_resolution_scale_y() > 1) &&
        regs.Get<reg::RB_SURFACE_INFO>().surface_pitch <= 320) {
      draw_util::Scissor pg_scissor;
      draw_util::GetScissor(regs, pg_scissor);
      if (pg_scissor.extent[1] <= pg_int_rows) {
        modification.pixel.param_gen_integer = 1;
      }
    }
  } else {
    modification.pixel.param_gen_enable = 0;
    modification.pixel.param_gen_interpolator = 0;
    modification.pixel.param_gen_point = 0;
  }

  if (render_target_cache_.GetPath() ==
      RenderTargetCache::Path::kHostRenderTargets) {
    using DepthStencilMode =
        SpirvShaderTranslator::Modification::DepthStencilMode;
    if (shader.implicit_early_z_write_allowed() &&
        (!shader.writes_color_target(0) ||
         !draw_util::DoesCoverageDependOnAlpha(
             regs.Get<reg::RB_COLORCONTROL>()))) {
      modification.pixel.depth_stencil_mode = DepthStencilMode::kEarlyHint;
    } else {
      modification.pixel.depth_stencil_mode = DepthStencilMode::kNoModifiers;
    }
  }

  return modification;
}

bool VulkanPipelineCache::EnsureShadersTranslated(
    VulkanShader::VulkanTranslation* vertex_shader,
    VulkanShader::VulkanTranslation* pixel_shader) {
  // Edge flags are not supported yet (because polygon primitives are not).
  assert_true(register_file_.Get<reg::SQ_PROGRAM_CNTL>().vs_export_mode !=
                  xenos::VertexShaderExportMode::kPosition2VectorsEdge &&
              register_file_.Get<reg::SQ_PROGRAM_CNTL>().vs_export_mode !=
                  xenos::VertexShaderExportMode::kPosition2VectorsEdgeKill);
  assert_false(register_file_.Get<reg::SQ_PROGRAM_CNTL>().gen_index_vtx);
  if (xdr_hints_active_) {
    // XeniaDestiny: a hinted translation may be queued or running on a
    // creation thread - wait for it (promoted to the front of the queue).
    for (VulkanShader::VulkanTranslation* t : {vertex_shader, pixel_shader}) {
      if (!t) {
        continue;
      }
      bool first = true;
      while (true) {
        {
          std::lock_guard<std::mutex> lock(creation_request_lock_);
          if (!translation_pending_.count(t)) {
            break;
          }
          if (first && XdrPromoteTranslationLocked(t)) {
            ++xdr_draw_translations_;
          }
        }
        first = false;
        creation_request_cond_.notify_all();
        xe::threading::Sleep(std::chrono::microseconds(200));
      }
    }
  }
  if (!vertex_shader->is_translated()) {
    ++xdr_draw_translations_;
    uint64_t xdr_t0 = xe::Clock::QueryHostTickCount();
    struct XdrTimer {
      uint64_t t0;
      ~XdrTimer() { XdrFrame().translate_ticks += xe::Clock::QueryHostTickCount() - t0; }
    } xdr_timer{xdr_t0};
    vertex_shader->shader().AnalyzeUcode(ucode_disasm_buffer_);
    if (!TranslateAnalyzedShader(*shader_translator_, *vertex_shader)) {
      XELOGE("Failed to translate the vertex shader!");
      return false;
    }
    StoreShaderIfNeeded(vertex_shader->shader());  // XeniaDestiny
  }
  if (!vertex_shader->is_valid()) {
    // Translation attempted previously, but not valid.
    return false;
  }
  if (pixel_shader != nullptr) {
    if (!pixel_shader->is_translated()) {
      ++xdr_draw_translations_;
      uint64_t xdr_t0 = xe::Clock::QueryHostTickCount();
      struct XdrTimer {
        uint64_t t0;
        ~XdrTimer() { XdrFrame().translate_ticks += xe::Clock::QueryHostTickCount() - t0; }
      } xdr_timer{xdr_t0};
      pixel_shader->shader().AnalyzeUcode(ucode_disasm_buffer_);
      if (!TranslateAnalyzedShader(*shader_translator_, *pixel_shader)) {
        XELOGE("Failed to translate the pixel shader!");
        return false;
      }
      StoreShaderIfNeeded(pixel_shader->shader());  // XeniaDestiny
    }
    if (!pixel_shader->is_valid()) {
      // Translation attempted previously, but not valid.
      return false;
    }
  }
  return true;
}

// XeniaDestiny (vulkan_async_shaders).
bool VulkanPipelineCache::TranslateOnProcessorThread(
    VulkanShader::VulkanTranslation* t) {
  struct XdrTimer {
    uint64_t t0 = xe::Clock::QueryHostTickCount();
    ~XdrTimer() { XdrFrame().translate_ticks += xe::Clock::QueryHostTickCount() - t0; }
  } xdr_timer;
  if (!t->shader().is_ucode_analyzed()) {
    t->shader().AnalyzeUcode(ucode_disasm_buffer_);
  }
  if (!TranslateAnalyzedShader(*shader_translator_, *t)) {
    XELOGE("Failed to translate a shader!");
    return false;
  }
  StoreShaderIfNeeded(t->shader());
  return true;
}

VulkanPipelineCache::XdrTranslationState
VulkanPipelineCache::EnsureShadersTranslatedAsync(
    VulkanShader::VulkanTranslation* vertex_shader,
    VulkanShader::VulkanTranslation* pixel_shader, bool sync_only) {
  if (!cvars::vulkan_async_shaders || creation_threads_.empty()) {
    return EnsureShadersTranslated(vertex_shader, pixel_shader)
               ? XdrTranslationState::kReady
               : XdrTranslationState::kFailed;
  }
  bool pending = false;
  uint64_t freq = xe::Clock::QueryHostTickFrequency();
  uint64_t budget =
      freq * uint64_t(std::max(cvars::vulkan_async_shader_budget_ms, 0)) / 1000;
  for (VulkanShader::VulkanTranslation* t : {vertex_shader, pixel_shader}) {
    if (!t) {
      continue;
    }
    bool is_pending;
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      is_pending = translation_pending_.count(t) != 0;
    }
    if (is_pending) {
      if (xdr_hints_active_) {
        // XeniaDestiny: a draw needs a hinted translation not started yet.
        std::lock_guard<std::mutex> lock(creation_request_lock_);
        if (XdrPromoteTranslationLocked(t)) {
          ++xdr_draw_translations_;
          creation_request_cond_.notify_all();
        }
      }
      if (!sync_only) {
        pending = true;
        continue;
      }
      // A draw that writes guest memory waits for its translation.
      while (true) {
        {
          std::lock_guard<std::mutex> lock(creation_request_lock_);
          if (!translation_pending_.count(t)) {
            break;
          }
        }
        xe::threading::Sleep(std::chrono::microseconds(200));
      }
    }
    if (!t->is_translated()) {
      ++xdr_draw_translations_;
      if (sync_only || translation_budget_used_ticks_ < budget) {
        uint64_t t0 = xe::Clock::QueryHostTickCount();
        bool ok = TranslateOnProcessorThread(t);
        translation_budget_used_ticks_ += xe::Clock::QueryHostTickCount() - t0;
        if (!ok) {
          return XdrTranslationState::kFailed;
        }
      } else {
        // Analysis touches the shader shared by all its modifications: done
        // here, on the thread that owns them. The SPIR-V goes to a creation
        // thread.
        if (!t->shader().is_ucode_analyzed()) {
          t->shader().AnalyzeUcode(ucode_disasm_buffer_);
        }
        StoreShaderIfNeeded(t->shader());
        {
          std::lock_guard<std::mutex> lock(creation_request_lock_);
          translation_pending_.insert(t);
          translation_queue_.push_back(t);
        }
        creation_request_cond_.notify_one();
        ++xdr_translations_async_;
        if (xdr_translations_async_ <= 10 || xdr_translations_async_ % 500 == 0) {
          XELOGI("XDR: shaders: {:016X} translated on a creation thread (#{}, the submission's budget used)",
                 t->shader().ucode_data_hash(), xdr_translations_async_);
        }
        pending = true;
        continue;
      }
    }
    if (!t->is_valid()) {
      return XdrTranslationState::kFailed;
    }
  }
  if (pending) {
    ++xdr_draws_deferred_;
    return XdrTranslationState::kPending;
  }
  return XdrTranslationState::kReady;
}

bool VulkanPipelineCache::ConfigurePipeline(
    VulkanShader::VulkanTranslation* vertex_shader,
    VulkanShader::VulkanTranslation* pixel_shader,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask,
    VulkanRenderTargetCache::RenderPassKey render_pass_key,
    const VkPipeline*& pipeline_handle_out,
    const PipelineLayoutProvider*& pipeline_layout_out, bool xdr_create_now) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  // Ensure shaders are translated - needed now for GetCurrentStateDescription.
  if (!EnsureShadersTranslated(vertex_shader, pixel_shader)) {
    return false;
  }
  if (xdr_hints_active_) {
    // XeniaDestiny (SC-B): a shader translated ahead is stored when a draw uses it.
    StoreShaderIfNeeded(vertex_shader->shader());
    if (pixel_shader) {
      StoreShaderIfNeeded(pixel_shader->shader());
    }
  }

  PipelineDescription description;
  if (!GetCurrentStateDescription(
          vertex_shader, pixel_shader, primitive_processing_result,
          normalized_depth_control, normalized_color_mask, render_pass_key,
          description)) {
    return false;
  }
  // XeniaDestiny: the handle, not the VkPipeline - a creation thread may still
  // be writing it.
  if (last_pipeline_ && last_pipeline_->first == description) {
    pipeline_handle_out = &last_pipeline_->second.pipeline;
    pipeline_layout_out = last_pipeline_->second.pipeline_layout;
    return true;
  }
  auto it = pipelines_.find(description);
  if (it != pipelines_.end()) {
    if (xdr_hints_active_ &&
        it->second.pipeline == VK_NULL_HANDLE) {
      // XeniaDestiny: a hinted pipeline not created yet - a draw needs it now.
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      if (XdrPromotePipelineLocked(&*it)) {
        ++xdr_draw_pipelines_;
        ++XdrFrame().draw_creations;
        ++creation_queued_in_submission_;
        creation_request_cond_.notify_one();
      } else if (xdr_hint_inflight_.count(&*it)) {
        // Being created ahead right now: this submission's end waits for it
        // (bounded) like for a draw-requested one.
        xdr_wait_hint_inflight_ = true;
        ++creation_queued_in_submission_;
      }
    }
    if (!it->second.xdr_used) {
      XdrOnFirstUse(*it);
    }
    last_pipeline_ = &*it;
    pipeline_handle_out = &it->second.pipeline;
    pipeline_layout_out = it->second.pipeline_layout;
    return true;
  }

  // Create the pipeline if not the latest and not already existing.
  // XeniaDestiny: the layout, geometry shader and render pass lookups are in
  // PrepareCreationArguments, shared with the shader storage loader.
  const PipelineLayoutProvider* pipeline_layout =
      GetPipelineLayoutForShaders(vertex_shader, pixel_shader);
  if (!pipeline_layout) {
    return false;
  }
  PipelineCreationArguments creation_arguments;
  if (!PrepareCreationArguments(description, vertex_shader, pixel_shader,
                                creation_arguments)) {
    return false;
  }
  auto& pipeline =
      *pipelines_.emplace(description, Pipeline(pipeline_layout)).first;
  creation_arguments.pipeline = &pipeline;
  ++xdr_draw_pipelines_;
  ++XdrFrame().draw_creations;
  if (!creation_threads_.empty() && !xdr_create_now) {
    // XeniaDestiny: submit the pipeline for creation to any available thread;
    // EndSubmission waits for it before the draws binding it are executed. The
    // map's nodes don't move, so the handle and the creation arguments stay
    // valid while other pipelines are added.
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      creation_queue_.push_back(creation_arguments);
    }
    creation_request_cond_.notify_one();
    ++creation_queued_in_submission_;
  } else if (!EnsurePipelineCreated(creation_arguments)) {
    return false;
  }
  // XeniaDestiny: stored when requested, as Direct3D 12 does - a description
  // whose creation fails is dropped again by the next storage load.
  StorePipeline(description);
  XdrOnFirstUse(pipeline);
  last_pipeline_ = &pipeline;
  pipeline_handle_out = &pipeline.second.pipeline;
  pipeline_layout_out = pipeline_layout;
  return true;
}

// XeniaDestiny: split out of ConfigurePipeline (same lookups) for the shader
// storage loader.
const VulkanPipelineCache::PipelineLayoutProvider*
VulkanPipelineCache::GetPipelineLayoutForShaders(
    const VulkanShader::VulkanTranslation* vertex_shader,
    const VulkanShader::VulkanTranslation* pixel_shader) const {
  return command_processor_.GetPipelineLayout(
      pixel_shader ? static_cast<const VulkanShader&>(pixel_shader->shader())
                         .GetTextureBindingsAfterTranslation()
                         .size()
                   : 0,
      pixel_shader ? static_cast<const VulkanShader&>(pixel_shader->shader())
                         .GetSamplerBindingsAfterTranslation()
                         .size()
                   : 0,
      static_cast<const VulkanShader&>(vertex_shader->shader())
          .GetTextureBindingsAfterTranslation()
          .size(),
      static_cast<const VulkanShader&>(vertex_shader->shader())
          .GetSamplerBindingsAfterTranslation()
          .size());
}

bool VulkanPipelineCache::PrepareCreationArguments(
    const PipelineDescription& description,
    const VulkanShader::VulkanTranslation* vertex_shader,
    const VulkanShader::VulkanTranslation* pixel_shader,
    PipelineCreationArguments& creation_arguments_out) {
  VkShaderModule geometry_shader = VK_NULL_HANDLE;
  GeometryShaderKey geometry_shader_key;
  // XeniaDestiny: the translated vertex shader outputs gl_CullDistance[1] for
  // the vertex kill flag (oPts.z) when the device supports cull distances -
  // the geometry shader's gl_in[] must declare it too, and culls with it.
  bool vertex_kill_cull_distance =
      (vertex_shader->shader().writes_point_size_edge_flag_kill_vertex() &
       0b100) &&
      command_processor_.GetVulkanDevice()->properties().shaderCullDistance;
  if (GetGeometryShaderKey(
          description.geometry_shader,
          SpirvShaderTranslator::Modification(vertex_shader->modification()),
          SpirvShaderTranslator::Modification(
              pixel_shader ? pixel_shader->modification() : 0),
          geometry_shader_key, vertex_kill_cull_distance)) {
    geometry_shader = GetGeometryShader(geometry_shader_key);
    if (geometry_shader == VK_NULL_HANDLE) {
      return false;
    }
  }
  VkRenderPass render_pass =
      render_target_cache_.GetPath() ==
              RenderTargetCache::Path::kPixelShaderInterlock
          ? render_target_cache_.GetFragmentShaderInterlockRenderPass()
          : render_target_cache_.GetHostRenderTargetsRenderPass(
                description.render_pass_key);
  if (render_pass == VK_NULL_HANDLE) {
    return false;
  }
  // Set by the caller once the pipeline is in pipelines_.
  creation_arguments_out.pipeline = nullptr;
  creation_arguments_out.vertex_shader = vertex_shader;
  creation_arguments_out.pixel_shader = pixel_shader;
  creation_arguments_out.geometry_shader = geometry_shader;
  creation_arguments_out.render_pass = render_pass;
  return true;
}

bool VulkanPipelineCache::TranslateAnalyzedShader(
    SpirvShaderTranslator& translator,
    VulkanShader::VulkanTranslation& translation) {
  VulkanShader& shader = static_cast<VulkanShader&>(translation.shader());

  // Perform translation.
  // If this fails the shader will be marked as invalid and ignored later.
  if (!translator.TranslateAnalyzedShader(translation)) {
    XELOGE("Shader {:016X} translation failed; marking as ignored",
           shader.ucode_data_hash());
    return false;
  }
  if (translation.GetOrCreateShaderModule() == VK_NULL_HANDLE) {
    return false;
  }

  // TODO(Triang3l): Log that the shader has been successfully translated in
  // common code.

  // Set up the texture binding layout.
  // XeniaDestiny: the shader storage loader translates on several threads, and
  // the layout map is shared between shaders.
  std::lock_guard<std::mutex> layouts_lock(layouts_mutex_);
  if (shader.EnterBindingLayoutUserUIDSetup()) {
    // Obtain the unique IDs of the binding layout if there are any texture
    // bindings, for invalidation in the command processor.
    size_t texture_binding_layout_uid = kLayoutUIDEmpty;
    const std::vector<VulkanShader::TextureBinding>& texture_bindings =
        shader.GetTextureBindingsAfterTranslation();
    size_t texture_binding_count = texture_bindings.size();
    if (texture_binding_count) {
      size_t texture_binding_layout_bytes =
          texture_binding_count * sizeof(*texture_bindings.data());
      uint64_t texture_binding_layout_hash =
          XXH3_64bits(texture_bindings.data(), texture_binding_layout_bytes);
      auto found_range =
          texture_binding_layout_map_.equal_range(texture_binding_layout_hash);
      for (auto it = found_range.first; it != found_range.second; ++it) {
        if (it->second.vector_span_length == texture_binding_count &&
            !std::memcmp(
                texture_binding_layouts_.data() + it->second.vector_span_offset,
                texture_bindings.data(), texture_binding_layout_bytes)) {
          texture_binding_layout_uid = it->second.uid;
          break;
        }
      }
      if (texture_binding_layout_uid == kLayoutUIDEmpty) {
        static_assert(
            kLayoutUIDEmpty == 0,
            "Layout UID is size + 1 because it's assumed that 0 is the UID for "
            "an empty layout");
        texture_binding_layout_uid = texture_binding_layout_map_.size() + 1;
        LayoutUID new_uid;
        new_uid.uid = texture_binding_layout_uid;
        new_uid.vector_span_offset = texture_binding_layouts_.size();
        new_uid.vector_span_length = texture_binding_count;
        texture_binding_layouts_.resize(new_uid.vector_span_offset +
                                        texture_binding_count);
        std::memcpy(
            texture_binding_layouts_.data() + new_uid.vector_span_offset,
            texture_bindings.data(), texture_binding_layout_bytes);
        texture_binding_layout_map_.emplace(texture_binding_layout_hash,
                                            new_uid);
      }
    }
    shader.SetTextureBindingLayoutUserUID(texture_binding_layout_uid);

    // Use the sampler count for samplers because it's the only thing that must
    // be the same for layouts to be compatible in this case
    // (instruction-specified parameters are used as overrides for creating
    // actual samplers).
    static_assert(
        kLayoutUIDEmpty == 0,
        "Empty layout UID is assumed to be 0 because for bindful samplers, the "
        "UID is their count");
    shader.SetSamplerBindingLayoutUserUID(
        shader.GetSamplerBindingsAfterTranslation().size());
  }

  return true;
}

void VulkanPipelineCache::WritePipelineRenderTargetDescription(
    reg::RB_BLENDCONTROL blend_control, uint32_t write_mask,
    PipelineRenderTarget& render_target_out) const {
  if (write_mask) {
    assert_zero(write_mask & ~uint32_t(0b1111));
    // 32 because of 0x1F mask, for safety (all unknown to zero).
    static const PipelineBlendFactor kBlendFactorMap[32] = {
        /*  0 */ PipelineBlendFactor::kZero,
        /*  1 */ PipelineBlendFactor::kOne,
        /*  2 */ PipelineBlendFactor::kZero,  // ?
        /*  3 */ PipelineBlendFactor::kZero,  // ?
        /*  4 */ PipelineBlendFactor::kSrcColor,
        /*  5 */ PipelineBlendFactor::kOneMinusSrcColor,
        /*  6 */ PipelineBlendFactor::kSrcAlpha,
        /*  7 */ PipelineBlendFactor::kOneMinusSrcAlpha,
        /*  8 */ PipelineBlendFactor::kDstColor,
        /*  9 */ PipelineBlendFactor::kOneMinusDstColor,
        /* 10 */ PipelineBlendFactor::kDstAlpha,
        /* 11 */ PipelineBlendFactor::kOneMinusDstAlpha,
        /* 12 */ PipelineBlendFactor::kConstantColor,
        /* 13 */ PipelineBlendFactor::kOneMinusConstantColor,
        /* 14 */ PipelineBlendFactor::kConstantAlpha,
        /* 15 */ PipelineBlendFactor::kOneMinusConstantAlpha,
        /* 16 */ PipelineBlendFactor::kSrcAlphaSaturate,
    };
    render_target_out.src_color_blend_factor =
        kBlendFactorMap[uint32_t(blend_control.color_srcblend)];
    render_target_out.dst_color_blend_factor =
        kBlendFactorMap[uint32_t(blend_control.color_destblend)];
    render_target_out.color_blend_op = blend_control.color_comb_fcn;
    render_target_out.src_alpha_blend_factor =
        kBlendFactorMap[uint32_t(blend_control.alpha_srcblend)];
    render_target_out.dst_alpha_blend_factor =
        kBlendFactorMap[uint32_t(blend_control.alpha_destblend)];
    render_target_out.alpha_blend_op = blend_control.alpha_comb_fcn;
    if (!command_processor_.GetVulkanDevice()
             ->properties()
             .constantAlphaColorBlendFactors) {
      if (blend_control.color_srcblend == xenos::BlendFactor::kConstantAlpha) {
        render_target_out.src_color_blend_factor =
            PipelineBlendFactor::kConstantColor;
      } else if (blend_control.color_srcblend ==
                 xenos::BlendFactor::kOneMinusConstantAlpha) {
        render_target_out.src_color_blend_factor =
            PipelineBlendFactor::kOneMinusConstantColor;
      }
      if (blend_control.color_destblend == xenos::BlendFactor::kConstantAlpha) {
        render_target_out.dst_color_blend_factor =
            PipelineBlendFactor::kConstantColor;
      } else if (blend_control.color_destblend ==
                 xenos::BlendFactor::kOneMinusConstantAlpha) {
        render_target_out.dst_color_blend_factor =
            PipelineBlendFactor::kOneMinusConstantColor;
      }
    }
  } else {
    render_target_out.src_color_blend_factor = PipelineBlendFactor::kOne;
    render_target_out.dst_color_blend_factor = PipelineBlendFactor::kZero;
    render_target_out.color_blend_op = xenos::BlendOp::kAdd;
    render_target_out.src_alpha_blend_factor = PipelineBlendFactor::kOne;
    render_target_out.dst_alpha_blend_factor = PipelineBlendFactor::kZero;
    render_target_out.alpha_blend_op = xenos::BlendOp::kAdd;
  }
  render_target_out.color_write_mask = write_mask;
}

bool VulkanPipelineCache::GetCurrentStateDescription(
    const VulkanShader::VulkanTranslation* vertex_shader,
    const VulkanShader::VulkanTranslation* pixel_shader,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask,
    VulkanRenderTargetCache::RenderPassKey render_pass_key,
    PipelineDescription& description_out) const {
  description_out.Reset();

  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();

  const RegisterFile& regs = register_file_;
  auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();

  description_out.vertex_shader_hash =
      vertex_shader->shader().ucode_data_hash();
  description_out.vertex_shader_modification = vertex_shader->modification();
  if (pixel_shader) {
    description_out.pixel_shader_hash =
        pixel_shader->shader().ucode_data_hash();
    description_out.pixel_shader_modification = pixel_shader->modification();
  }
  description_out.render_pass_key = render_pass_key;

  // TODO(Triang3l): Implement primitive types currently using geometry shaders
  // without them.
  PipelineGeometryShader geometry_shader = PipelineGeometryShader::kNone;
  PipelinePrimitiveTopology primitive_topology;
  switch (primitive_processing_result.host_primitive_type) {
    case xenos::PrimitiveType::kPointList:
      geometry_shader = PipelineGeometryShader::kPointList;
      primitive_topology = PipelinePrimitiveTopology::kPointList;
      break;
    case xenos::PrimitiveType::kLineList:
      primitive_topology = PipelinePrimitiveTopology::kLineList;
      break;
    case xenos::PrimitiveType::kLineStrip:
      primitive_topology = PipelinePrimitiveTopology::kLineStrip;
      break;
    case xenos::PrimitiveType::kTriangleList:
      primitive_topology = PipelinePrimitiveTopology::kTriangleList;
      break;
    case xenos::PrimitiveType::kTriangleFan:
      // The check should be performed at primitive processing time.
      assert_true(device_properties.triangleFans);
      primitive_topology = PipelinePrimitiveTopology::kTriangleFan;
      break;
    case xenos::PrimitiveType::kTriangleStrip:
      primitive_topology = PipelinePrimitiveTopology::kTriangleStrip;
      break;
    case xenos::PrimitiveType::kRectangleList:
      geometry_shader = PipelineGeometryShader::kRectangleList;
      primitive_topology = PipelinePrimitiveTopology::kTriangleList;
      break;
    case xenos::PrimitiveType::kQuadList:
      geometry_shader = PipelineGeometryShader::kQuadList;
      primitive_topology = PipelinePrimitiveTopology::kLineListWithAdjacency;
      break;
    default:
      // TODO(Triang3l): All primitive types and tessellation.
      return false;
  }
  description_out.geometry_shader = geometry_shader;
  description_out.primitive_topology = primitive_topology;
  description_out.primitive_restart =
      primitive_processing_result.host_primitive_reset_enabled;

  description_out.depth_clamp_enable =
      device_properties.depthClamp &&
      regs.Get<reg::PA_CL_CLIP_CNTL>().clip_disable;

  // TODO(Triang3l): Tessellation.
  bool primitive_polygonal = draw_util::IsPrimitivePolygonal(regs);
  if (primitive_polygonal) {
    // Vulkan only allows the polygon mode to be set for both faces - pick the
    // most special one (more likely to represent the developer's deliberate
    // intentions - fill is very generic, wireframe is common in debug, points
    // are for pretty unusual things, but closer to debug purposes too - on the
    // Xenos, points have the lowest register value and triangles have the
    // highest) based on which faces are not culled.
    bool cull_front = pa_su_sc_mode_cntl.cull_front;
    bool cull_back = pa_su_sc_mode_cntl.cull_back;
    description_out.cull_front = cull_front;
    description_out.cull_back = cull_back;
    if (device_properties.fillModeNonSolid) {
      xenos::PolygonType polygon_type = xenos::PolygonType::kTriangles;
      if (!cull_front) {
        polygon_type =
            std::min(polygon_type, pa_su_sc_mode_cntl.polymode_front_ptype);
      }
      if (!cull_back) {
        polygon_type =
            std::min(polygon_type, pa_su_sc_mode_cntl.polymode_back_ptype);
      }
      if (pa_su_sc_mode_cntl.poly_mode != xenos::PolygonModeEnable::kDualMode) {
        polygon_type = xenos::PolygonType::kTriangles;
      }
      switch (polygon_type) {
        case xenos::PolygonType::kPoints:
          // When points are not supported, use lines instead, preserving
          // debug-like purpose.
          description_out.polygon_mode = device_properties.pointPolygons
                                             ? PipelinePolygonMode::kPoint
                                             : PipelinePolygonMode::kLine;
          break;
        case xenos::PolygonType::kLines:
          description_out.polygon_mode = PipelinePolygonMode::kLine;
          break;
        case xenos::PolygonType::kTriangles:
          description_out.polygon_mode = PipelinePolygonMode::kFill;
          break;
        default:
          assert_unhandled_case(polygon_type);
          return false;
      }
    } else {
      description_out.polygon_mode = PipelinePolygonMode::kFill;
    }
    description_out.front_face_clockwise = pa_su_sc_mode_cntl.face != 0;
  } else {
    description_out.polygon_mode = PipelinePolygonMode::kFill;
  }

  if (render_target_cache_.GetPath() ==
      RenderTargetCache::Path::kHostRenderTargets) {
    if (render_pass_key.depth_and_color_used & 1) {
      if (normalized_depth_control.z_enable) {
        description_out.depth_write_enable =
            normalized_depth_control.z_write_enable;
        description_out.depth_compare_op = normalized_depth_control.zfunc;
      } else {
        description_out.depth_compare_op = xenos::CompareFunction::kAlways;
      }
      if (normalized_depth_control.stencil_enable) {
        description_out.stencil_test_enable = 1;
        description_out.stencil_front_fail_op =
            normalized_depth_control.stencilfail;
        description_out.stencil_front_pass_op =
            normalized_depth_control.stencilzpass;
        description_out.stencil_front_depth_fail_op =
            normalized_depth_control.stencilzfail;
        description_out.stencil_front_compare_op =
            normalized_depth_control.stencilfunc;
        if (primitive_polygonal && normalized_depth_control.backface_enable) {
          description_out.stencil_back_fail_op =
              normalized_depth_control.stencilfail_bf;
          description_out.stencil_back_pass_op =
              normalized_depth_control.stencilzpass_bf;
          description_out.stencil_back_depth_fail_op =
              normalized_depth_control.stencilzfail_bf;
          description_out.stencil_back_compare_op =
              normalized_depth_control.stencilfunc_bf;
        } else {
          description_out.stencil_back_fail_op =
              description_out.stencil_front_fail_op;
          description_out.stencil_back_pass_op =
              description_out.stencil_front_pass_op;
          description_out.stencil_back_depth_fail_op =
              description_out.stencil_front_depth_fail_op;
          description_out.stencil_back_compare_op =
              description_out.stencil_front_compare_op;
        }
      }
    }

    // Color blending and write masks (filled only for the attachments present
    // in the render pass object).
    uint32_t render_pass_color_rts = render_pass_key.depth_and_color_used >> 1;
    assert_true(device_properties.independentBlend);
    uint32_t render_pass_color_rts_remaining = render_pass_color_rts;
    uint32_t color_rt_index;
    while (xe::bit_scan_forward(render_pass_color_rts_remaining,
                                &color_rt_index)) {
      render_pass_color_rts_remaining &= ~(uint32_t(1) << color_rt_index);
      WritePipelineRenderTargetDescription(
          regs.Get<reg::RB_BLENDCONTROL>(
              reg::RB_BLENDCONTROL::rt_register_indices[color_rt_index]),
          (normalized_color_mask >> (color_rt_index * 4)) & 0b1111,
          description_out.render_targets[color_rt_index]);
    }
  }

  return true;
}

bool VulkanPipelineCache::ArePipelineRequirementsMet(
    const PipelineDescription& description) const {
  VkShaderStageFlags vertex_shader_stage =
      Shader::IsHostVertexShaderTypeDomain(
          SpirvShaderTranslator::Modification(
              description.vertex_shader_modification)
              .vertex.host_vertex_shader_type)
          ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT
          : VK_SHADER_STAGE_VERTEX_BIT;
  if (!(guest_shader_vertex_stages_ & vertex_shader_stage)) {
    return false;
  }

  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();

  if (!device_properties.geometryShader &&
      description.geometry_shader != PipelineGeometryShader::kNone) {
    return false;
  }

  if (!device_properties.triangleFans &&
      description.primitive_topology ==
          PipelinePrimitiveTopology::kTriangleFan) {
    return false;
  }

  if (!device_properties.depthClamp && description.depth_clamp_enable) {
    return false;
  }

  if (!device_properties.pointPolygons &&
      description.polygon_mode == PipelinePolygonMode::kPoint) {
    return false;
  }

  if (!device_properties.fillModeNonSolid &&
      description.polygon_mode != PipelinePolygonMode::kFill) {
    return false;
  }

  assert_true(device_properties.independentBlend);

  if (!device_properties.constantAlphaColorBlendFactors) {
    uint32_t color_rts_remaining =
        description.render_pass_key.depth_and_color_used >> 1;
    uint32_t color_rt_index;
    while (xe::bit_scan_forward(color_rts_remaining, &color_rt_index)) {
      color_rts_remaining &= ~(uint32_t(1) << color_rt_index);
      const PipelineRenderTarget& color_rt =
          description.render_targets[color_rt_index];
      if (color_rt.src_color_blend_factor ==
              PipelineBlendFactor::kConstantAlpha ||
          color_rt.src_color_blend_factor ==
              PipelineBlendFactor::kOneMinusConstantAlpha ||
          color_rt.dst_color_blend_factor ==
              PipelineBlendFactor::kConstantAlpha ||
          color_rt.dst_color_blend_factor ==
              PipelineBlendFactor::kOneMinusConstantAlpha) {
        return false;
      }
    }
  }

  return true;
}

bool VulkanPipelineCache::GetGeometryShaderKey(
    PipelineGeometryShader geometry_shader_type,
    SpirvShaderTranslator::Modification vertex_shader_modification,
    SpirvShaderTranslator::Modification pixel_shader_modification,
    GeometryShaderKey& key_out, bool vertex_kill_cull_distance) {
  if (geometry_shader_type == PipelineGeometryShader::kNone) {
    return false;
  }
  // For kPointListAsTriangleStrip, output_point_parameters has a different
  // meaning (the coordinates, not the size). However, the AsTriangleStrip host
  // vertex shader types are needed specifically when geometry shaders are not
  // supported as fallbacks.
  if (vertex_shader_modification.vertex.host_vertex_shader_type ==
          Shader::HostVertexShaderType::kPointListAsTriangleStrip ||
      vertex_shader_modification.vertex.host_vertex_shader_type ==
          Shader::HostVertexShaderType::kRectangleListAsTriangleStrip) {
    assert_always();
    return false;
  }
  GeometryShaderKey key;
  key.type = geometry_shader_type;
  // TODO(Triang3l): Once all needed inputs and outputs are added, uncomment the
  // real counts here.
  key.interpolator_count =
      xe::bit_count(vertex_shader_modification.vertex.interpolator_mask);
  key.user_clip_plane_count =
      /* vertex_shader_modification.vertex.user_clip_plane_count */ 0;
  key.user_clip_plane_cull =
      /* vertex_shader_modification.vertex.user_clip_plane_cull */ 0;
  // XeniaDestiny: was 0 - the vertex shader's gl_CullDistance[0] (vertex
  // kill, AND mode) is now an input of the geometry shader.
  key.has_vertex_kill_and = vertex_kill_cull_distance ? 1 : 0;
  key.has_point_size =
      vertex_shader_modification.vertex.output_point_parameters;
  key.has_point_coordinates = pixel_shader_modification.pixel.param_gen_point;
  key_out = key;
  return true;
}

VkShaderModule VulkanPipelineCache::GetGeometryShader(GeometryShaderKey key) {
  auto it = geometry_shaders_.find(key);
  if (it != geometry_shaders_.end()) {
    return it->second;
  }

  std::vector<spv::Id> id_vector_temp;
  std::vector<unsigned int> uint_vector_temp;

  spv::ExecutionMode input_primitive_execution_mode = spv::ExecutionMode(0);
  uint32_t input_primitive_vertex_count = 0;
  spv::ExecutionMode output_primitive_execution_mode = spv::ExecutionMode(0);
  uint32_t output_max_vertices = 0;
  switch (key.type) {
    case PipelineGeometryShader::kPointList:
      // Point to a strip of 2 triangles.
      input_primitive_execution_mode = spv::ExecutionModeInputPoints;
      input_primitive_vertex_count = 1;
      output_primitive_execution_mode = spv::ExecutionModeOutputTriangleStrip;
      output_max_vertices = 4;
      break;
    case PipelineGeometryShader::kRectangleList:
      // Triangle to a strip of 2 triangles.
      input_primitive_execution_mode = spv::ExecutionModeTriangles;
      input_primitive_vertex_count = 3;
      output_primitive_execution_mode = spv::ExecutionModeOutputTriangleStrip;
      output_max_vertices = 4;
      break;
    case PipelineGeometryShader::kQuadList:
      // 4 vertices passed via a line list with adjacency to a strip of 2
      // triangles.
      input_primitive_execution_mode = spv::ExecutionModeInputLinesAdjacency;
      input_primitive_vertex_count = 4;
      output_primitive_execution_mode = spv::ExecutionModeOutputTriangleStrip;
      output_max_vertices = 4;
      break;
    default:
      assert_unhandled_case(key.type);
  }

  uint32_t clip_distance_count =
      key.user_clip_plane_cull ? 0 : key.user_clip_plane_count;
  uint32_t cull_distance_count =
      (key.user_clip_plane_cull ? key.user_clip_plane_count : 0) +
      key.has_vertex_kill_and;

  SpirvBuilder builder(spv::Spv_1_0,
                       (SpirvShaderTranslator::kSpirvMagicToolId << 16) | 1,
                       nullptr);
  spv::Id ext_inst_glsl_std_450 = builder.import("GLSL.std.450");
  builder.addCapability(spv::CapabilityGeometry);
  if (clip_distance_count) {
    builder.addCapability(spv::CapabilityClipDistance);
  }
  if (cull_distance_count) {
    builder.addCapability(spv::CapabilityCullDistance);
  }
  builder.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
  builder.setSource(spv::SourceLanguageUnknown, 0);

  // TODO(Triang3l): Shader float controls (NaN preservation most importantly).

  std::vector<spv::Id> main_interface;

  spv::Id type_void = builder.makeVoidType();
  spv::Id type_bool = builder.makeBoolType();
  spv::Id type_bool4 = builder.makeVectorType(type_bool, 4);
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_float = builder.makeFloatType(32);
  spv::Id type_float2 = builder.makeVectorType(type_float, 2);
  spv::Id type_float4 = builder.makeVectorType(type_float, 4);
  spv::Id type_clip_distances =
      clip_distance_count
          ? builder.makeArrayType(
                type_float, builder.makeUintConstant(clip_distance_count), 0)
          : spv::NoType;
  spv::Id type_cull_distances =
      cull_distance_count
          ? builder.makeArrayType(
                type_float, builder.makeUintConstant(cull_distance_count), 0)
          : spv::NoType;

  // System constants.
  // For points:
  // - float2 point_constant_diameter
  // - float2 point_screen_diameter_to_ndc_radius
  enum PointConstant : uint32_t {
    kPointConstantConstantDiameter,
    kPointConstantScreenDiameterToNdcRadius,
    kPointConstantCount,
  };
  spv::Id type_system_constants = spv::NoType;
  if (key.type == PipelineGeometryShader::kPointList) {
    id_vector_temp.clear();
    id_vector_temp.resize(kPointConstantCount);
    id_vector_temp[kPointConstantConstantDiameter] = type_float2;
    id_vector_temp[kPointConstantScreenDiameterToNdcRadius] = type_float2;
    type_system_constants =
        builder.makeStructType(id_vector_temp, "XeSystemConstants");
    builder.addMemberName(type_system_constants, kPointConstantConstantDiameter,
                          "point_constant_diameter");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantConstantDiameter,
        spv::DecorationOffset,
        int(offsetof(SpirvShaderTranslator::SystemConstants,
                     point_constant_diameter)));
    builder.addMemberName(type_system_constants,
                          kPointConstantScreenDiameterToNdcRadius,
                          "point_screen_diameter_to_ndc_radius");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantScreenDiameterToNdcRadius,
        spv::DecorationOffset,
        int(offsetof(SpirvShaderTranslator::SystemConstants,
                     point_screen_diameter_to_ndc_radius)));
  }
  spv::Id uniform_system_constants = spv::NoResult;
  if (type_system_constants != spv::NoType) {
    builder.addDecoration(type_system_constants, spv::DecorationBlock);
    uniform_system_constants = builder.createVariable(
        spv::NoPrecision, spv::StorageClassUniform, type_system_constants,
        "xe_uniform_system_constants");
    builder.addDecoration(uniform_system_constants,
                          spv::DecorationDescriptorSet,
                          int(SpirvShaderTranslator::kDescriptorSetConstants));
    builder.addDecoration(uniform_system_constants, spv::DecorationBinding,
                          int(SpirvShaderTranslator::kConstantBufferSystem));
    // Generating SPIR-V 1.0, no need to add bindings to the entry point's
    // interface until SPIR-V 1.4.
  }

  // Inputs and outputs - matching glslang order, in gl_PerVertex gl_in[],
  // user-defined outputs, user-defined inputs, out gl_PerVertex.
  // TODO(Triang3l): Point parameters from the system uniform buffer.

  spv::Id const_input_primitive_vertex_count =
      builder.makeUintConstant(input_primitive_vertex_count);

  // in gl_PerVertex gl_in[].
  // gl_Position.
  id_vector_temp.clear();
  uint32_t member_in_gl_per_vertex_position = uint32_t(id_vector_temp.size());
  id_vector_temp.push_back(type_float4);
  spv::Id const_member_in_gl_per_vertex_position =
      builder.makeIntConstant(int32_t(member_in_gl_per_vertex_position));
  // gl_ClipDistance.
  uint32_t member_in_gl_per_vertex_clip_distance = UINT32_MAX;
  spv::Id const_member_in_gl_per_vertex_clip_distance = spv::NoResult;
  if (clip_distance_count) {
    member_in_gl_per_vertex_clip_distance = uint32_t(id_vector_temp.size());
    id_vector_temp.push_back(type_clip_distances);
    const_member_in_gl_per_vertex_clip_distance =
        builder.makeIntConstant(int32_t(member_in_gl_per_vertex_clip_distance));
  }
  // gl_CullDistance.
  uint32_t member_in_gl_per_vertex_cull_distance = UINT32_MAX;
  if (cull_distance_count) {
    member_in_gl_per_vertex_cull_distance = uint32_t(id_vector_temp.size());
    id_vector_temp.push_back(type_cull_distances);
  }
  // Structure and array.
  spv::Id type_struct_in_gl_per_vertex =
      builder.makeStructType(id_vector_temp, "gl_PerVertex");
  builder.addMemberName(type_struct_in_gl_per_vertex,
                        member_in_gl_per_vertex_position, "gl_Position");
  builder.addMemberDecoration(type_struct_in_gl_per_vertex,
                              member_in_gl_per_vertex_position,
                              spv::DecorationBuiltIn, spv::BuiltInPosition);
  if (clip_distance_count) {
    builder.addMemberName(type_struct_in_gl_per_vertex,
                          member_in_gl_per_vertex_clip_distance,
                          "gl_ClipDistance");
    builder.addMemberDecoration(
        type_struct_in_gl_per_vertex, member_in_gl_per_vertex_clip_distance,
        spv::DecorationBuiltIn, spv::BuiltInClipDistance);
  }
  if (cull_distance_count) {
    builder.addMemberName(type_struct_in_gl_per_vertex,
                          member_in_gl_per_vertex_cull_distance,
                          "gl_CullDistance");
    builder.addMemberDecoration(
        type_struct_in_gl_per_vertex, member_in_gl_per_vertex_cull_distance,
        spv::DecorationBuiltIn, spv::BuiltInCullDistance);
  }
  builder.addDecoration(type_struct_in_gl_per_vertex, spv::DecorationBlock);
  spv::Id type_array_in_gl_per_vertex = builder.makeArrayType(
      type_struct_in_gl_per_vertex, const_input_primitive_vertex_count, 0);
  spv::Id in_gl_per_vertex =
      builder.createVariable(spv::NoPrecision, spv::StorageClassInput,
                             type_array_in_gl_per_vertex, "gl_in");
  main_interface.push_back(in_gl_per_vertex);

  uint32_t output_location = 0;

  // Interpolators outputs.
  std::array<spv::Id, xenos::kMaxInterpolators> out_interpolators;
  for (uint32_t i = 0; i < key.interpolator_count; ++i) {
    spv::Id out_interpolator = builder.createVariable(
        spv::NoPrecision, spv::StorageClassOutput, type_float4,
        fmt::format("xe_out_interpolator_{}", i).c_str());
    out_interpolators[i] = out_interpolator;
    builder.addDecoration(out_interpolator, spv::DecorationLocation,
                          int(output_location));
    builder.addDecoration(out_interpolator, spv::DecorationInvariant);
    main_interface.push_back(out_interpolator);
    ++output_location;
  }

  // Point coordinate output.
  spv::Id out_point_coordinates = spv::NoResult;
  if (key.has_point_coordinates) {
    out_point_coordinates =
        builder.createVariable(spv::NoPrecision, spv::StorageClassOutput,
                               type_float2, "xe_out_point_coordinates");
    builder.addDecoration(out_point_coordinates, spv::DecorationLocation,
                          int(output_location));
    builder.addDecoration(out_point_coordinates, spv::DecorationInvariant);
    main_interface.push_back(out_point_coordinates);
    ++output_location;
  }

  uint32_t input_location = 0;

  // Interpolator inputs.
  std::array<spv::Id, xenos::kMaxInterpolators> in_interpolators;
  for (uint32_t i = 0; i < key.interpolator_count; ++i) {
    spv::Id in_interpolator = builder.createVariable(
        spv::NoPrecision, spv::StorageClassInput,
        builder.makeArrayType(type_float4, const_input_primitive_vertex_count,
                              0),
        fmt::format("xe_in_interpolator_{}", i).c_str());
    in_interpolators[i] = in_interpolator;
    builder.addDecoration(in_interpolator, spv::DecorationLocation,
                          int(input_location));
    main_interface.push_back(in_interpolator);
    ++input_location;
  }

  // Point size input.
  spv::Id in_point_size = spv::NoResult;
  if (key.has_point_size) {
    in_point_size = builder.createVariable(
        spv::NoPrecision, spv::StorageClassInput,
        builder.makeArrayType(type_float, const_input_primitive_vertex_count,
                              0),
        "xe_in_point_size");
    builder.addDecoration(in_point_size, spv::DecorationLocation,
                          int(input_location));
    main_interface.push_back(in_point_size);
    ++input_location;
  }

  // out gl_PerVertex.
  // gl_Position.
  id_vector_temp.clear();
  uint32_t member_out_gl_per_vertex_position = uint32_t(id_vector_temp.size());
  id_vector_temp.push_back(type_float4);
  spv::Id const_member_out_gl_per_vertex_position =
      builder.makeIntConstant(int32_t(member_out_gl_per_vertex_position));
  // gl_ClipDistance.
  uint32_t member_out_gl_per_vertex_clip_distance = UINT32_MAX;
  spv::Id const_member_out_gl_per_vertex_clip_distance = spv::NoResult;
  if (clip_distance_count) {
    member_out_gl_per_vertex_clip_distance = uint32_t(id_vector_temp.size());
    id_vector_temp.push_back(type_clip_distances);
    const_member_out_gl_per_vertex_clip_distance = builder.makeIntConstant(
        int32_t(member_out_gl_per_vertex_clip_distance));
  }
  // Structure.
  spv::Id type_struct_out_gl_per_vertex =
      builder.makeStructType(id_vector_temp, "gl_PerVertex");
  builder.addMemberName(type_struct_out_gl_per_vertex,
                        member_out_gl_per_vertex_position, "gl_Position");
  builder.addMemberDecoration(type_struct_out_gl_per_vertex,
                              member_out_gl_per_vertex_position,
                              spv::DecorationBuiltIn, spv::BuiltInPosition);
  if (clip_distance_count) {
    builder.addMemberName(type_struct_out_gl_per_vertex,
                          member_out_gl_per_vertex_clip_distance,
                          "gl_ClipDistance");
    builder.addMemberDecoration(
        type_struct_out_gl_per_vertex, member_out_gl_per_vertex_clip_distance,
        spv::DecorationBuiltIn, spv::BuiltInClipDistance);
  }
  builder.addDecoration(type_struct_out_gl_per_vertex, spv::DecorationBlock);
  spv::Id out_gl_per_vertex =
      builder.createVariable(spv::NoPrecision, spv::StorageClassOutput,
                             type_struct_out_gl_per_vertex, "");
  builder.addDecoration(out_gl_per_vertex, spv::DecorationInvariant);
  main_interface.push_back(out_gl_per_vertex);

  // Begin the main function.
  std::vector<spv::Id> main_param_types;
  std::vector<std::vector<spv::Decoration>> main_precisions;
  spv::Block* main_entry;
  spv::Function* main_function =
      builder.makeFunctionEntry(spv::NoPrecision, type_void, "main",
                                main_param_types, main_precisions, &main_entry);
  spv::Instruction* entry_point =
      builder.addEntryPoint(spv::ExecutionModelGeometry, main_function, "main");
  for (spv::Id interface_id : main_interface) {
    entry_point->addIdOperand(interface_id);
  }
  builder.addExecutionMode(main_function, input_primitive_execution_mode);
  builder.addExecutionMode(main_function, spv::ExecutionModeInvocations, 1);
  builder.addExecutionMode(main_function, output_primitive_execution_mode);
  builder.addExecutionMode(main_function, spv::ExecutionModeOutputVertices,
                           int(output_max_vertices));

  // Note that after every OpEmitVertex, all output variables are undefined.

  // Discard the whole primitive if any vertex has a NaN position (may also be
  // set to NaN for emulation of vertex killing with the OR operator).
  for (uint32_t i = 0; i < input_primitive_vertex_count; ++i) {
    id_vector_temp.clear();
    id_vector_temp.push_back(builder.makeIntConstant(int32_t(i)));
    id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
    spv::Id position_is_nan = builder.createUnaryOp(
        spv::OpAny, type_bool,
        builder.createUnaryOp(
            spv::OpIsNan, type_bool4,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput,
                                          in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision)));
    spv::Block& discard_predecessor = *builder.getBuildPoint();
    spv::Block& discard_then_block = builder.makeNewBlock();
    spv::Block& discard_merge_block = builder.makeNewBlock();
    builder.createSelectionMerge(&discard_merge_block,
                                 spv::SelectionControlDontFlattenMask);
    {
      std::unique_ptr<spv::Instruction> branch_conditional_op(
          std::make_unique<spv::Instruction>(spv::OpBranchConditional));
      branch_conditional_op->addIdOperand(position_is_nan);
      branch_conditional_op->addIdOperand(discard_then_block.getId());
      branch_conditional_op->addIdOperand(discard_merge_block.getId());
      branch_conditional_op->addImmediateOperand(1);
      branch_conditional_op->addImmediateOperand(2);
      discard_predecessor.addInstruction(std::move(branch_conditional_op));
    }
    discard_then_block.addPredecessor(&discard_predecessor);
    discard_merge_block.addPredecessor(&discard_predecessor);
    builder.setBuildPoint(&discard_then_block);
    builder.createNoResultOp(spv::OpReturn);
    builder.setBuildPoint(&discard_merge_block);
  }

  // Cull the whole primitive if any cull distance for all vertices in the
  // primitive is < 0.
  // TODO(Triang3l): For points, handle ps_ucp_mode (transform the host clip
  // space to the guest one, calculate the distances to the user clip planes,
  // cull using the distance from the center for modes 0, 1 and 2, cull and clip
  // per-vertex for modes 2 and 3) - except for the vertex kill flag.
  if (cull_distance_count) {
    spv::Id const_member_in_gl_per_vertex_cull_distance =
        builder.makeIntConstant(int32_t(member_in_gl_per_vertex_cull_distance));
    spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
    spv::Id cull_condition = spv::NoResult;
    for (uint32_t i = 0; i < cull_distance_count; ++i) {
      for (uint32_t j = 0; j < input_primitive_vertex_count; ++j) {
        id_vector_temp.clear();
        id_vector_temp.push_back(builder.makeIntConstant(int32_t(j)));
        id_vector_temp.push_back(const_member_in_gl_per_vertex_cull_distance);
        id_vector_temp.push_back(builder.makeIntConstant(int32_t(i)));
        spv::Id cull_distance_is_negative = builder.createBinOp(
            spv::OpFOrdLessThan, type_bool,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput,
                                          in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision),
            const_float_0);
        if (cull_condition != spv::NoResult) {
          cull_condition =
              builder.createBinOp(spv::OpLogicalAnd, type_bool, cull_condition,
                                  cull_distance_is_negative);
        } else {
          cull_condition = cull_distance_is_negative;
        }
      }
    }
    assert_true(cull_condition != spv::NoResult);
    spv::Block& discard_predecessor = *builder.getBuildPoint();
    spv::Block& discard_then_block = builder.makeNewBlock();
    spv::Block& discard_merge_block = builder.makeNewBlock();
    builder.createSelectionMerge(&discard_merge_block,
                                 spv::SelectionControlDontFlattenMask);
    {
      std::unique_ptr<spv::Instruction> branch_conditional_op(
          std::make_unique<spv::Instruction>(spv::OpBranchConditional));
      branch_conditional_op->addIdOperand(cull_condition);
      branch_conditional_op->addIdOperand(discard_then_block.getId());
      branch_conditional_op->addIdOperand(discard_merge_block.getId());
      branch_conditional_op->addImmediateOperand(1);
      branch_conditional_op->addImmediateOperand(2);
      discard_predecessor.addInstruction(std::move(branch_conditional_op));
    }
    discard_then_block.addPredecessor(&discard_predecessor);
    discard_merge_block.addPredecessor(&discard_predecessor);
    builder.setBuildPoint(&discard_then_block);
    builder.createNoResultOp(spv::OpReturn);
    builder.setBuildPoint(&discard_merge_block);
  }

  switch (key.type) {
    case PipelineGeometryShader::kPointList: {
      // Expand the point sprite, with left-to-right, top-to-bottom UVs.

      spv::Id const_int_0 = builder.makeIntConstant(0);
      spv::Id const_int_1 = builder.makeIntConstant(1);
      spv::Id const_float_0 = builder.makeFloatConstant(0.0f);

      // Load the point diameter in guest pixels.
      id_vector_temp.clear();
      id_vector_temp.push_back(
          builder.makeIntConstant(int32_t(kPointConstantConstantDiameter)));
      id_vector_temp.push_back(const_int_0);
      spv::Id point_guest_diameter_x = builder.createLoad(
          builder.createAccessChain(spv::StorageClassUniform,
                                    uniform_system_constants, id_vector_temp),
          spv::NoPrecision);
      id_vector_temp.back() = const_int_1;
      spv::Id point_guest_diameter_y = builder.createLoad(
          builder.createAccessChain(spv::StorageClassUniform,
                                    uniform_system_constants, id_vector_temp),
          spv::NoPrecision);
      if (key.has_point_size) {
        // The vertex shader's header writes -1.0 to point_size by default, so
        // any non-negative value means that it was overwritten by the
        // translated vertex shader, and needs to be used instead of the
        // constant size. The per-vertex diameter is already clamped in the
        // vertex shader (combined with making it non-negative).
        id_vector_temp.clear();
        // 0 is the input primitive vertex index.
        id_vector_temp.push_back(const_int_0);
        spv::Id point_vertex_diameter = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_point_size,
                                      id_vector_temp),
            spv::NoPrecision);
        spv::Id point_vertex_diameter_written =
            builder.createBinOp(spv::OpFOrdGreaterThanEqual, type_bool,
                                point_vertex_diameter, const_float_0);
        point_guest_diameter_x = builder.createTriOp(
            spv::OpSelect, type_float, point_vertex_diameter_written,
            point_vertex_diameter, point_guest_diameter_x);
        point_guest_diameter_y = builder.createTriOp(
            spv::OpSelect, type_float, point_vertex_diameter_written,
            point_vertex_diameter, point_guest_diameter_y);
      }

      // 4D5307F1 has zero-size snowflakes, drop them quicker, and also drop
      // points with a constant size of zero since point lists may also be used
      // as just "compute" with memexport.
      spv::Id point_size_not_zero = builder.createBinOp(
          spv::OpLogicalAnd, type_bool,
          builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                              point_guest_diameter_x, const_float_0),
          builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                              point_guest_diameter_y, const_float_0));
      spv::Block& point_size_zero_predecessor = *builder.getBuildPoint();
      spv::Block& point_size_zero_then_block = builder.makeNewBlock();
      spv::Block& point_size_zero_merge_block = builder.makeNewBlock();
      builder.createSelectionMerge(&point_size_zero_merge_block,
                                   spv::SelectionControlDontFlattenMask);
      {
        std::unique_ptr<spv::Instruction> branch_conditional_op(
            std::make_unique<spv::Instruction>(spv::OpBranchConditional));
        branch_conditional_op->addIdOperand(point_size_not_zero);
        branch_conditional_op->addIdOperand(
            point_size_zero_merge_block.getId());
        branch_conditional_op->addIdOperand(point_size_zero_then_block.getId());
        branch_conditional_op->addImmediateOperand(2);
        branch_conditional_op->addImmediateOperand(1);
        point_size_zero_predecessor.addInstruction(
            std::move(branch_conditional_op));
      }
      point_size_zero_then_block.addPredecessor(&point_size_zero_predecessor);
      point_size_zero_merge_block.addPredecessor(&point_size_zero_predecessor);
      builder.setBuildPoint(&point_size_zero_then_block);
      builder.createNoResultOp(spv::OpReturn);
      builder.setBuildPoint(&point_size_zero_merge_block);

      // Transform the diameter in the guest screen coordinates to radius in the
      // normalized device coordinates, and then to the clip space by
      // multiplying by W.
      id_vector_temp.clear();
      id_vector_temp.push_back(builder.makeIntConstant(
          int32_t(kPointConstantScreenDiameterToNdcRadius)));
      id_vector_temp.push_back(const_int_0);
      spv::Id point_radius_x = builder.createNoContractionBinOp(
          spv::OpFMul, type_float, point_guest_diameter_x,
          builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants,
                                                       id_vector_temp),
                             spv::NoPrecision));
      id_vector_temp.back() = const_int_1;
      spv::Id point_radius_y = builder.createNoContractionBinOp(
          spv::OpFMul, type_float, point_guest_diameter_y,
          builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants,
                                                       id_vector_temp),
                             spv::NoPrecision));
      id_vector_temp.clear();
      // 0 is the input primitive vertex index.
      id_vector_temp.push_back(const_int_0);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
      spv::Id point_position = builder.createLoad(
          builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                    id_vector_temp),
          spv::NoPrecision);
      spv::Id point_w =
          builder.createCompositeExtract(point_position, type_float, 3);
      point_radius_x = builder.createNoContractionBinOp(
          spv::OpFMul, type_float, point_radius_x, point_w);
      point_radius_y = builder.createNoContractionBinOp(
          spv::OpFMul, type_float, point_radius_y, point_w);

      // Load the inputs for the guest point.
      // Interpolators.
      std::array<spv::Id, xenos::kMaxInterpolators> point_interpolators;
      id_vector_temp.clear();
      // 0 is the input primitive vertex index.
      id_vector_temp.push_back(const_int_0);
      for (uint32_t i = 0; i < key.interpolator_count; ++i) {
        point_interpolators[i] = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput,
                                      in_interpolators[i], id_vector_temp),
            spv::NoPrecision);
      }
      // Positions.
      spv::Id point_x =
          builder.createCompositeExtract(point_position, type_float, 0);
      spv::Id point_y =
          builder.createCompositeExtract(point_position, type_float, 1);
      std::array<spv::Id, 2> point_edge_x, point_edge_y;
      for (uint32_t i = 0; i < 2; ++i) {
        spv::Op point_radius_add_op = i ? spv::OpFAdd : spv::OpFSub;
        point_edge_x[i] = builder.createNoContractionBinOp(
            point_radius_add_op, type_float, point_x, point_radius_x);
        point_edge_y[i] = builder.createNoContractionBinOp(
            point_radius_add_op, type_float, point_y, point_radius_y);
      };
      spv::Id point_z =
          builder.createCompositeExtract(point_position, type_float, 2);
      // Clip distances.
      spv::Id point_clip_distances = spv::NoResult;
      if (clip_distance_count) {
        id_vector_temp.clear();
        // 0 is the input primitive vertex index.
        id_vector_temp.push_back(const_int_0);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
        point_clip_distances = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                      id_vector_temp),
            spv::NoPrecision);
      }

      for (uint32_t i = 0; i < 4; ++i) {
        // Same interpolators for the entire sprite.
        for (uint32_t j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(point_interpolators[j], out_interpolators[j]);
        }
        // Top-left, bottom-left, top-right, bottom-right order (chosen
        // arbitrarily, simply based on counterclockwise meaning front with
        // frontFace = VkFrontFace(0), but faceness is ignored for non-polygon
        // primitive types).
        uint32_t point_vertex_x = i >> 1;
        uint32_t point_vertex_y = i & 1;
        // Point coordinates.
        if (key.has_point_coordinates) {
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.makeFloatConstant(float(point_vertex_x)));
          id_vector_temp.push_back(
              builder.makeFloatConstant(float(point_vertex_y)));
          builder.createStore(
              builder.makeCompositeConstant(type_float2, id_vector_temp),
              out_point_coordinates);
        }
        // Position.
        id_vector_temp.clear();
        id_vector_temp.push_back(point_edge_x[point_vertex_x]);
        id_vector_temp.push_back(point_edge_y[point_vertex_y]);
        id_vector_temp.push_back(point_z);
        id_vector_temp.push_back(point_w);
        spv::Id point_vertex_position =
            builder.createCompositeConstruct(type_float4, id_vector_temp);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(
            point_vertex_position,
            builder.createAccessChain(spv::StorageClassOutput,
                                      out_gl_per_vertex, id_vector_temp));
        // Clip distances.
        // TODO(Triang3l): Handle ps_ucp_mode properly, clip expanded points if
        // needed.
        if (clip_distance_count) {
          id_vector_temp.clear();
          id_vector_temp.push_back(
              const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(
              point_clip_distances,
              builder.createAccessChain(spv::StorageClassOutput,
                                        out_gl_per_vertex, id_vector_temp));
        }
        // Emit the vertex.
        builder.createNoResultOp(spv::OpEmitVertex);
      }
      builder.createNoResultOp(spv::OpEndPrimitive);
    } break;

    case PipelineGeometryShader::kRectangleList: {
      // Construct a strip with the fourth vertex generated by mirroring a
      // vertex across the longest edge (the diagonal).
      //
      // Possible options:
      //
      // 0---1
      // |  /|
      // | / |  - 12 is the longest edge, strip 0123 (most commonly used)
      // |/  |    v3 = v0 + (v1 - v0) + (v2 - v0), or v3 = -v0 + v1 + v2
      // 2--[3]
      //
      // 1---2
      // |  /|
      // | / |  - 20 is the longest edge, strip 1203
      // |/  |
      // 0--[3]
      //
      // 2---0
      // |  /|
      // | / |  - 01 is the longest edge, strip 2013
      // |/  |
      // 1--[3]

      spv::Id const_int_0 = builder.makeIntConstant(0);
      spv::Id const_int_1 = builder.makeIntConstant(1);
      spv::Id const_int_2 = builder.makeIntConstant(2);
      spv::Id const_int_3 = builder.makeIntConstant(3);

      // Get squares of edge lengths to choose the longest edge.
      // [0] - 12, [1] - 20, [2] - 01.
      spv::Id edge_lengths[3];
      id_vector_temp.resize(3);
      id_vector_temp[1] = const_member_in_gl_per_vertex_position;
      for (uint32_t i = 0; i < 3; ++i) {
        id_vector_temp[0] = builder.makeIntConstant(int32_t((1 + i) % 3));
        id_vector_temp[2] = const_int_0;
        spv::Id edge_0_x = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                      id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[2] = const_int_1;
        spv::Id edge_0_y = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                      id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = builder.makeIntConstant(int32_t((2 + i) % 3));
        id_vector_temp[2] = const_int_0;
        spv::Id edge_1_x = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                      id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[2] = const_int_1;
        spv::Id edge_1_y = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                      id_vector_temp),
            spv::NoPrecision);
        spv::Id edge_x =
            builder.createBinOp(spv::OpFSub, type_float, edge_1_x, edge_0_x);
        spv::Id edge_y =
            builder.createBinOp(spv::OpFSub, type_float, edge_1_y, edge_0_y);
        edge_lengths[i] = builder.createBinOp(
            spv::OpFAdd, type_float,
            builder.createBinOp(spv::OpFMul, type_float, edge_x, edge_x),
            builder.createBinOp(spv::OpFMul, type_float, edge_y, edge_y));
      }

      // Choose the index of the first vertex in the strip based on which edge
      // is the longest, and calculate the indices of the other vertices.
      spv::Id vertex_indices[3];
      // If 12 > 20 && 12 > 01, then 12 is the longest edge, and the strip is
      // 0123. Otherwise, if 20 > 01, then 20 is the longest, and the strip is
      // 1203, but if not, 01 is the longest, and the strip is 2013.
      vertex_indices[0] = builder.createTriOp(
          spv::OpSelect, type_int,
          builder.createBinOp(
              spv::OpLogicalAnd, type_bool,
              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                  edge_lengths[0], edge_lengths[1]),
              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                  edge_lengths[0], edge_lengths[2])),
          const_int_0,
          builder.createTriOp(
              spv::OpSelect, type_int,
              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                  edge_lengths[1], edge_lengths[2]),
              const_int_1, const_int_2));
      for (uint32_t i = 1; i < 3; ++i) {
        // vertex_indices[i] = (vertex_indices[0] + i) % 3
        spv::Id vertex_index_without_wrapping =
            builder.createBinOp(spv::OpIAdd, type_int, vertex_indices[0],
                                builder.makeIntConstant(int32_t(i)));
        vertex_indices[i] = builder.createTriOp(
            spv::OpSelect, type_int,
            builder.createBinOp(spv::OpSLessThan, type_bool,
                                vertex_index_without_wrapping, const_int_3),
            vertex_index_without_wrapping,
            builder.createBinOp(spv::OpISub, type_int,
                                vertex_index_without_wrapping, const_int_3));
      }

      // Initialize the point coordinates output for safety if this shader type
      // is used with has_point_coordinates for some reason.
      spv::Id const_point_coordinates_zero = spv::NoResult;
      if (key.has_point_coordinates) {
        spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_float_0);
        id_vector_temp.push_back(const_float_0);
        const_point_coordinates_zero =
            builder.makeCompositeConstant(type_float2, id_vector_temp);
      }

      // Emit the triangle in the strip that consists of the original vertices.
      for (uint32_t i = 0; i < 3; ++i) {
        spv::Id vertex_index = vertex_indices[i];
        // Interpolators.
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_index);
        for (uint32_t j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(
              builder.createLoad(builder.createAccessChain(
                                     spv::StorageClassInput,
                                     in_interpolators[j], id_vector_temp),
                                 spv::NoPrecision),
              out_interpolators[j]);
        }
        // Point coordinates.
        if (key.has_point_coordinates) {
          builder.createStore(const_point_coordinates_zero,
                              out_point_coordinates);
        }
        // Position.
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_index);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
        spv::Id vertex_position = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                      id_vector_temp),
            spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(
            vertex_position,
            builder.createAccessChain(spv::StorageClassOutput,
                                      out_gl_per_vertex, id_vector_temp));
        // Clip distances.
        if (clip_distance_count) {
          id_vector_temp.clear();
          id_vector_temp.push_back(vertex_index);
          id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
          spv::Id vertex_clip_distances = builder.createLoad(
              builder.createAccessChain(spv::StorageClassInput,
                                        in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(
              vertex_clip_distances,
              builder.createAccessChain(spv::StorageClassOutput,
                                        out_gl_per_vertex, id_vector_temp));
        }
        // Emit the vertex.
        builder.createNoResultOp(spv::OpEmitVertex);
      }

      // Construct the fourth vertex.
      // Interpolators.
      for (uint32_t i = 0; i < key.interpolator_count; ++i) {
        spv::Id in_interpolator = in_interpolators[i];
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_indices[0]);
        spv::Id vertex_interpolator_v0 = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_interpolator,
                                      id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = vertex_indices[1];
        spv::Id vertex_interpolator_v01 = builder.createNoContractionBinOp(
            spv::OpFSub, type_float4,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput,
                                          in_interpolator, id_vector_temp),
                spv::NoPrecision),
            vertex_interpolator_v0);
        id_vector_temp[0] = vertex_indices[2];
        spv::Id vertex_interpolator_v3 = builder.createNoContractionBinOp(
            spv::OpFAdd, type_float4, vertex_interpolator_v01,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput,
                                          in_interpolator, id_vector_temp),
                spv::NoPrecision));
        builder.createStore(vertex_interpolator_v3, out_interpolators[i]);
      }
      // Point coordinates.
      if (key.has_point_coordinates) {
        builder.createStore(const_point_coordinates_zero,
                            out_point_coordinates);
      }
      // Position.
      id_vector_temp.clear();
      id_vector_temp.push_back(vertex_indices[0]);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
      spv::Id vertex_position_v0 = builder.createLoad(
          builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                    id_vector_temp),
          spv::NoPrecision);
      id_vector_temp[0] = vertex_indices[1];
      spv::Id vertex_position_v01 = builder.createNoContractionBinOp(
          spv::OpFSub, type_float4,
          builder.createLoad(
              builder.createAccessChain(spv::StorageClassInput,
                                        in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision),
          vertex_position_v0);
      id_vector_temp[0] = vertex_indices[2];
      spv::Id vertex_position_v3 = builder.createNoContractionBinOp(
          spv::OpFAdd, type_float4, vertex_position_v01,
          builder.createLoad(
              builder.createAccessChain(spv::StorageClassInput,
                                        in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision));
      id_vector_temp.clear();
      id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
      builder.createStore(
          vertex_position_v3,
          builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex,
                                    id_vector_temp));
      // Clip distances.
      for (uint32_t i = 0; i < clip_distance_count; ++i) {
        spv::Id const_int_i = builder.makeIntConstant(int32_t(i));
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_indices[0]);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
        id_vector_temp.push_back(const_int_i);
        spv::Id vertex_clip_distance_v0 = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                      id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = vertex_indices[1];
        spv::Id vertex_clip_distance_v01 = builder.createNoContractionBinOp(
            spv::OpFSub, type_float,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput,
                                          in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision),
            vertex_clip_distance_v0);
        id_vector_temp[0] = vertex_indices[2];
        spv::Id vertex_clip_distance_v3 = builder.createNoContractionBinOp(
            spv::OpFAdd, type_float, vertex_clip_distance_v01,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput,
                                          in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision));
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
        id_vector_temp.push_back(const_int_i);
        builder.createStore(
            vertex_clip_distance_v3,
            builder.createAccessChain(spv::StorageClassOutput,
                                      out_gl_per_vertex, id_vector_temp));
      }
      // Emit the vertex.
      builder.createNoResultOp(spv::OpEmitVertex);
      builder.createNoResultOp(spv::OpEndPrimitive);
    } break;

    case PipelineGeometryShader::kQuadList: {
      // Initialize the point coordinates output for safety if this shader type
      // is used with has_point_coordinates for some reason.
      spv::Id const_point_coordinates_zero = spv::NoResult;
      if (key.has_point_coordinates) {
        spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_float_0);
        id_vector_temp.push_back(const_float_0);
        const_point_coordinates_zero =
            builder.makeCompositeConstant(type_float2, id_vector_temp);
      }

      // Build the triangle strip from the original quad vertices in the
      // 0, 1, 3, 2 order (like specified for GL_QUAD_STRIP).
      // TODO(Triang3l): Find the correct decomposition of quads into triangles
      // on the real hardware.
      for (uint32_t i = 0; i < 4; ++i) {
        spv::Id const_vertex_index =
            builder.makeIntConstant(int32_t(i ^ (i >> 1)));
        // Interpolators.
        id_vector_temp.clear();
        id_vector_temp.push_back(const_vertex_index);
        for (uint32_t j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(
              builder.createLoad(builder.createAccessChain(
                                     spv::StorageClassInput,
                                     in_interpolators[j], id_vector_temp),
                                 spv::NoPrecision),
              out_interpolators[j]);
        }
        // Point coordinates.
        if (key.has_point_coordinates) {
          builder.createStore(const_point_coordinates_zero,
                              out_point_coordinates);
        }
        // Position.
        id_vector_temp.clear();
        id_vector_temp.push_back(const_vertex_index);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
        spv::Id vertex_position = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                      id_vector_temp),
            spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(
            vertex_position,
            builder.createAccessChain(spv::StorageClassOutput,
                                      out_gl_per_vertex, id_vector_temp));
        // Clip distances.
        if (clip_distance_count) {
          id_vector_temp.clear();
          id_vector_temp.push_back(const_vertex_index);
          id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
          spv::Id vertex_clip_distances = builder.createLoad(
              builder.createAccessChain(spv::StorageClassInput,
                                        in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(
              vertex_clip_distances,
              builder.createAccessChain(spv::StorageClassOutput,
                                        out_gl_per_vertex, id_vector_temp));
        }
        // Emit the vertex.
        builder.createNoResultOp(spv::OpEmitVertex);
      }
      builder.createNoResultOp(spv::OpEndPrimitive);
    } break;

    default:
      assert_unhandled_case(key.type);
  }

  // End the main function.
  builder.leaveFunction();

  // Serialize the shader code.
  std::vector<unsigned int> shader_code;
  builder.dump(shader_code);

  // Create the shader module, and store the handle even if creation fails not
  // to try to create it again later.
  VkShaderModule shader_module = ui::vulkan::util::CreateShaderModule(
      command_processor_.GetVulkanDevice(),
      reinterpret_cast<const uint32_t*>(shader_code.data()),
      sizeof(uint32_t) * shader_code.size());
  if (shader_module == VK_NULL_HANDLE) {
    XELOGE(
        "VulkanPipelineCache: Failed to create the primitive type geometry "
        "shader 0x{:08X}",
        key.key);
  }
  geometry_shaders_.emplace(key, shader_module);
  return shader_module;
}

bool VulkanPipelineCache::EnsurePipelineCreated(
    const PipelineCreationArguments& creation_arguments) {
  if (creation_arguments.pipeline->second.pipeline != VK_NULL_HANDLE) {
    return true;
  }

  // This function preferably should validate the description to prevent
  // unsupported behavior that may be dangerous/crashing because pipelines can
  // be created from the disk storage.

  if (creation_arguments.pixel_shader) {
    XELOGGPU("Creating graphics pipeline state with VS {:016X}, PS {:016X}",
             creation_arguments.vertex_shader->shader().ucode_data_hash(),
             creation_arguments.pixel_shader->shader().ucode_data_hash());
  } else {
    XELOGGPU("Creating graphics pipeline state with VS {:016X}",
             creation_arguments.vertex_shader->shader().ucode_data_hash());
  }

  const PipelineDescription& description = creation_arguments.pipeline->first;
  if (!ArePipelineRequirementsMet(description)) {
    assert_always(
        "When creating a new pipeline, the description must not require "
        "unsupported features, and when loading the pipeline storage, "
        "pipelines with unsupported features must be filtered out");
    return false;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();

  bool edram_fragment_shader_interlock =
      render_target_cache_.GetPath() ==
      RenderTargetCache::Path::kPixelShaderInterlock;

  std::array<VkPipelineShaderStageCreateInfo, 3> shader_stages;
  uint32_t shader_stage_count = 0;

  // Vertex or tessellation evaluation shader.
  assert_true(creation_arguments.vertex_shader->is_translated());
  if (!creation_arguments.vertex_shader->is_valid()) {
    return false;
  }
  VkPipelineShaderStageCreateInfo& shader_stage_vertex =
      shader_stages[shader_stage_count++];
  shader_stage_vertex.sType =
      VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  shader_stage_vertex.pNext = nullptr;
  shader_stage_vertex.flags = 0;
  shader_stage_vertex.stage = VK_SHADER_STAGE_VERTEX_BIT;
  shader_stage_vertex.module =
      creation_arguments.vertex_shader->shader_module();
  assert_true(shader_stage_vertex.module != VK_NULL_HANDLE);
  shader_stage_vertex.pName = "main";
  shader_stage_vertex.pSpecializationInfo = nullptr;
  // Geometry shader.
  if (creation_arguments.geometry_shader != VK_NULL_HANDLE) {
    VkPipelineShaderStageCreateInfo& shader_stage_geometry =
        shader_stages[shader_stage_count++];
    shader_stage_geometry.sType =
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_geometry.pNext = nullptr;
    shader_stage_geometry.flags = 0;
    shader_stage_geometry.stage = VK_SHADER_STAGE_GEOMETRY_BIT;
    shader_stage_geometry.module = creation_arguments.geometry_shader;
    shader_stage_geometry.pName = "main";
    shader_stage_geometry.pSpecializationInfo = nullptr;
  }
  // Fragment shader.
  VkPipelineShaderStageCreateInfo& shader_stage_fragment =
      shader_stages[shader_stage_count++];
  shader_stage_fragment.sType =
      VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  shader_stage_fragment.pNext = nullptr;
  shader_stage_fragment.flags = 0;
  shader_stage_fragment.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  shader_stage_fragment.module = VK_NULL_HANDLE;
  shader_stage_fragment.pName = "main";
  shader_stage_fragment.pSpecializationInfo = nullptr;
  if (creation_arguments.pixel_shader) {
    assert_true(creation_arguments.pixel_shader->is_translated());
    if (!creation_arguments.pixel_shader->is_valid()) {
      return false;
    }
    shader_stage_fragment.module =
        creation_arguments.pixel_shader->shader_module();
    assert_true(shader_stage_fragment.module != VK_NULL_HANDLE);
  } else {
    if (edram_fragment_shader_interlock) {
      shader_stage_fragment.module = depth_only_fragment_shader_;
    }
  }
  if (shader_stage_fragment.module == VK_NULL_HANDLE) {
    --shader_stage_count;
  }

  VkPipelineVertexInputStateCreateInfo vertex_input_state = {};
  vertex_input_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

  VkPipelineInputAssemblyStateCreateInfo input_assembly_state;
  input_assembly_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly_state.pNext = nullptr;
  input_assembly_state.flags = 0;
  switch (description.primitive_topology) {
    case PipelinePrimitiveTopology::kPointList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kLineList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kLineStrip:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
      break;
    case PipelinePrimitiveTopology::kTriangleList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kTriangleStrip:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
      break;
    case PipelinePrimitiveTopology::kTriangleFan:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
      break;
    case PipelinePrimitiveTopology::kLineListWithAdjacency:
      input_assembly_state.topology =
          VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kPatchList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    default:
      assert_unhandled_case(description.primitive_topology);
      return false;
  }
  input_assembly_state.primitiveRestartEnable =
      description.primitive_restart ? VK_TRUE : VK_FALSE;

  VkPipelineViewportStateCreateInfo viewport_state;
  viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport_state.pNext = nullptr;
  viewport_state.flags = 0;
  viewport_state.viewportCount = 1;
  viewport_state.pViewports = nullptr;
  viewport_state.scissorCount = 1;
  viewport_state.pScissors = nullptr;

  VkPipelineRasterizationStateCreateInfo rasterization_state = {};
  rasterization_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rasterization_state.depthClampEnable =
      description.depth_clamp_enable ? VK_TRUE : VK_FALSE;
  switch (description.polygon_mode) {
    case PipelinePolygonMode::kFill:
      rasterization_state.polygonMode = VK_POLYGON_MODE_FILL;
      break;
    case PipelinePolygonMode::kLine:
      rasterization_state.polygonMode = VK_POLYGON_MODE_LINE;
      break;
    case PipelinePolygonMode::kPoint:
      rasterization_state.polygonMode = VK_POLYGON_MODE_POINT;
      break;
    default:
      assert_unhandled_case(description.polygon_mode);
      return false;
  }
  rasterization_state.cullMode = VK_CULL_MODE_NONE;
  if (description.cull_front) {
    rasterization_state.cullMode |= VK_CULL_MODE_FRONT_BIT;
  }
  if (description.cull_back) {
    rasterization_state.cullMode |= VK_CULL_MODE_BACK_BIT;
  }
  rasterization_state.frontFace = description.front_face_clockwise
                                      ? VK_FRONT_FACE_CLOCKWISE
                                      : VK_FRONT_FACE_COUNTER_CLOCKWISE;
  // Depth bias is dynamic (even toggling - pipeline creation is expensive).
  // "If no depth attachment is present, r is undefined" in the depth bias
  // formula, though Z has no effect on anything if a depth attachment is not
  // used (the guest shader can't access Z), enabling only when there's a
  // depth / stencil attachment for correctness.
  rasterization_state.depthBiasEnable =
      (!edram_fragment_shader_interlock &&
       (description.render_pass_key.depth_and_color_used & 0b1))
          ? VK_TRUE
          : VK_FALSE;
  // TODO(Triang3l): Wide lines.
  rasterization_state.lineWidth = 1.0f;

  VkSampleMask sample_mask = UINT32_MAX;
  VkPipelineMultisampleStateCreateInfo multisample_state = {};
  multisample_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  if (description.render_pass_key.msaa_samples == xenos::MsaaSamples::k2X &&
      !render_target_cache_.IsMsaa2xSupported(
          !edram_fragment_shader_interlock &&
          description.render_pass_key.depth_and_color_used != 0)) {
    // Using sample 0 as 0 and 3 as 1 for 2x instead (not exactly the same
    // sample locations, but still top-left and bottom-right - however, this can
    // be adjusted with custom sample locations).
    multisample_state.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
    sample_mask = 0b1001;
    // TODO(Triang3l): Research sample mask behavior without attachments (in
    // Direct3D, it's completely ignored in this case).
    multisample_state.pSampleMask = &sample_mask;
  } else {
    multisample_state.rasterizationSamples = VkSampleCountFlagBits(
        uint32_t(1) << uint32_t(description.render_pass_key.msaa_samples));
  }

  VkPipelineDepthStencilStateCreateInfo depth_stencil_state = {};
  depth_stencil_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  depth_stencil_state.pNext = nullptr;
  if (!edram_fragment_shader_interlock) {
    if (description.depth_write_enable ||
        description.depth_compare_op != xenos::CompareFunction::kAlways) {
      depth_stencil_state.depthTestEnable = VK_TRUE;
      depth_stencil_state.depthWriteEnable =
          description.depth_write_enable ? VK_TRUE : VK_FALSE;
      depth_stencil_state.depthCompareOp =
          VkCompareOp(uint32_t(VK_COMPARE_OP_NEVER) +
                      uint32_t(description.depth_compare_op));
    }
    if (description.stencil_test_enable) {
      depth_stencil_state.stencilTestEnable = VK_TRUE;
      depth_stencil_state.front.failOp =
          VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                      uint32_t(description.stencil_front_fail_op));
      depth_stencil_state.front.passOp =
          VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                      uint32_t(description.stencil_front_pass_op));
      depth_stencil_state.front.depthFailOp =
          VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                      uint32_t(description.stencil_front_depth_fail_op));
      depth_stencil_state.front.compareOp =
          VkCompareOp(uint32_t(VK_COMPARE_OP_NEVER) +
                      uint32_t(description.stencil_front_compare_op));
      depth_stencil_state.back.failOp =
          VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                      uint32_t(description.stencil_back_fail_op));
      depth_stencil_state.back.passOp =
          VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                      uint32_t(description.stencil_back_pass_op));
      depth_stencil_state.back.depthFailOp =
          VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) +
                      uint32_t(description.stencil_back_depth_fail_op));
      depth_stencil_state.back.compareOp =
          VkCompareOp(uint32_t(VK_COMPARE_OP_NEVER) +
                      uint32_t(description.stencil_back_compare_op));
    }
  }

  VkPipelineColorBlendStateCreateInfo color_blend_state = {};
  color_blend_state.sType =
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  VkPipelineColorBlendAttachmentState
      color_blend_attachments[xenos::kMaxColorRenderTargets] = {};
  if (!edram_fragment_shader_interlock) {
    uint32_t color_rts_used =
        description.render_pass_key.depth_and_color_used >> 1;
    {
      static const VkBlendFactor kBlendFactorMap[] = {
          VK_BLEND_FACTOR_ZERO,
          VK_BLEND_FACTOR_ONE,
          VK_BLEND_FACTOR_SRC_COLOR,
          VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
          VK_BLEND_FACTOR_DST_COLOR,
          VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
          VK_BLEND_FACTOR_SRC_ALPHA,
          VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
          VK_BLEND_FACTOR_DST_ALPHA,
          VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
          VK_BLEND_FACTOR_CONSTANT_COLOR,
          VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
          VK_BLEND_FACTOR_CONSTANT_ALPHA,
          VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
          VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
      };
      // 8 entries for safety since 3 bits from the guest are passed directly.
      static const VkBlendOp kBlendOpMap[] = {VK_BLEND_OP_ADD,
                                              VK_BLEND_OP_SUBTRACT,
                                              VK_BLEND_OP_MIN,
                                              VK_BLEND_OP_MAX,
                                              VK_BLEND_OP_REVERSE_SUBTRACT,
                                              VK_BLEND_OP_ADD,
                                              VK_BLEND_OP_ADD,
                                              VK_BLEND_OP_ADD};
      assert_true(vulkan_device->properties().independentBlend);
      uint32_t color_rts_remaining = color_rts_used;
      uint32_t color_rt_index;
      while (xe::bit_scan_forward(color_rts_remaining, &color_rt_index)) {
        color_rts_remaining &= ~(uint32_t(1) << color_rt_index);
        VkPipelineColorBlendAttachmentState& color_blend_attachment =
            color_blend_attachments[color_rt_index];
        const PipelineRenderTarget& color_rt =
            description.render_targets[color_rt_index];
        if (color_rt.src_color_blend_factor != PipelineBlendFactor::kOne ||
            color_rt.dst_color_blend_factor != PipelineBlendFactor::kZero ||
            color_rt.color_blend_op != xenos::BlendOp::kAdd ||
            color_rt.src_alpha_blend_factor != PipelineBlendFactor::kOne ||
            color_rt.dst_alpha_blend_factor != PipelineBlendFactor::kZero ||
            color_rt.alpha_blend_op != xenos::BlendOp::kAdd) {
          color_blend_attachment.blendEnable = VK_TRUE;
          color_blend_attachment.srcColorBlendFactor =
              kBlendFactorMap[uint32_t(color_rt.src_color_blend_factor)];
          color_blend_attachment.dstColorBlendFactor =
              kBlendFactorMap[uint32_t(color_rt.dst_color_blend_factor)];
          color_blend_attachment.colorBlendOp =
              kBlendOpMap[uint32_t(color_rt.color_blend_op)];
          color_blend_attachment.srcAlphaBlendFactor =
              kBlendFactorMap[uint32_t(color_rt.src_alpha_blend_factor)];
          color_blend_attachment.dstAlphaBlendFactor =
              kBlendFactorMap[uint32_t(color_rt.dst_alpha_blend_factor)];
          color_blend_attachment.alphaBlendOp =
              kBlendOpMap[uint32_t(color_rt.alpha_blend_op)];
        }
        color_blend_attachment.colorWriteMask =
            VkColorComponentFlags(color_rt.color_write_mask);
      }
    }
    color_blend_state.attachmentCount = 32 - xe::lzcnt(color_rts_used);
    color_blend_state.pAttachments = color_blend_attachments;
  }

  std::array<VkDynamicState, 7> dynamic_states;
  VkPipelineDynamicStateCreateInfo dynamic_state;
  dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamic_state.pNext = nullptr;
  dynamic_state.flags = 0;
  dynamic_state.dynamicStateCount = 0;
  dynamic_state.pDynamicStates = dynamic_states.data();
  // Regardless of whether some of this state actually has any effect on the
  // pipeline, marking all as dynamic because otherwise, binding any pipeline
  // with such state not marked as dynamic will cause the dynamic state to be
  // invalidated (again, even if it has no effect).
  dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_VIEWPORT;
  dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_SCISSOR;
  if (!edram_fragment_shader_interlock) {
    dynamic_states[dynamic_state.dynamicStateCount++] =
        VK_DYNAMIC_STATE_DEPTH_BIAS;
    dynamic_states[dynamic_state.dynamicStateCount++] =
        VK_DYNAMIC_STATE_BLEND_CONSTANTS;
    dynamic_states[dynamic_state.dynamicStateCount++] =
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
    dynamic_states[dynamic_state.dynamicStateCount++] =
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
    dynamic_states[dynamic_state.dynamicStateCount++] =
        VK_DYNAMIC_STATE_STENCIL_REFERENCE;
  }

  VkGraphicsPipelineCreateInfo pipeline_create_info;
  pipeline_create_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pipeline_create_info.pNext = nullptr;
  pipeline_create_info.flags = 0;
  pipeline_create_info.stageCount = shader_stage_count;
  pipeline_create_info.pStages = shader_stages.data();
  pipeline_create_info.pVertexInputState = &vertex_input_state;
  pipeline_create_info.pInputAssemblyState = &input_assembly_state;
  pipeline_create_info.pTessellationState = nullptr;
  pipeline_create_info.pViewportState = &viewport_state;
  pipeline_create_info.pRasterizationState = &rasterization_state;
  pipeline_create_info.pMultisampleState = &multisample_state;
  pipeline_create_info.pDepthStencilState = &depth_stencil_state;
  pipeline_create_info.pColorBlendState = &color_blend_state;
  pipeline_create_info.pDynamicState = &dynamic_state;
  pipeline_create_info.layout =
      creation_arguments.pipeline->second.pipeline_layout->GetPipelineLayout();
  pipeline_create_info.renderPass = creation_arguments.render_pass;
  pipeline_create_info.subpass = 0;
  pipeline_create_info.basePipelineHandle = VK_NULL_HANDLE;
  pipeline_create_info.basePipelineIndex = -1;

  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  VkPipeline pipeline;
  if (dfn.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1,
                                    &pipeline_create_info, nullptr,
                                    &pipeline) != VK_SUCCESS) {
    // TODO(Triang3l): Move these error messages outside.
    /* if (creation_arguments.pixel_shader) {
      XELOGE(
          "Failed to create graphics pipeline with VS {:016X}, PS {:016X}",
          creation_arguments.vertex_shader->shader().ucode_data_hash(),
          creation_arguments.pixel_shader->shader().ucode_data_hash());
    } else {
      XELOGE("Failed to create graphics pipeline with VS {:016X}",
             creation_arguments.vertex_shader->shader().ucode_data_hash());
    } */
    return false;
  }
  // XeniaDestiny: a release store - with vulkan_pipeline_wait_ms the deferred command buffer may read it while this thread writes.
  XdrStorePipeline(&creation_arguments.pipeline->second.pipeline, pipeline);
  return true;
}

// XeniaDestiny: persistent shader / pipeline storage (modeled on the Direct3D
// 12 PipelineCache's). Runs on the command processor thread, before the title
// is launched.
void VulkanPipelineCache::InitializeShaderStorage(
    const std::filesystem::path& cache_root, uint32_t title_id,
    bool blocking) {
  // Always blocking: everything stored is translated and created before
  // returning (the emulator calls this before launching the title).
  (void)blocking;
  ShutdownShaderStorage();

  auto shader_storage_shareable_root = cache_root / "shaders" / "shareable";
  {
    std::error_code create_error;
    std::filesystem::create_directories(shader_storage_shareable_root,
                                        create_error);
    if (!std::filesystem::is_directory(shader_storage_shareable_root,
                                       create_error)) {
      XELOGE(
          "XDR: shader storage: failed to create {}, persistent shader storage "
          "disabled",
          xe::path_to_utf8(shader_storage_shareable_root));
      return;
    }
  }

  const ui::vulkan::VulkanDevice* const vulkan_device =
      command_processor_.GetVulkanDevice();
  bool edram_fragment_shader_interlock =
      render_target_cache_.GetPath() ==
      RenderTargetCache::Path::kPixelShaderInterlock;

  uint32_t thread_count =
      std::max(std::min(xe::threading::logical_processor_count(),
                        XdrAffinityCpuCount()),
               uint32_t(2)) - 1;

  // XeniaDestiny (SC-B): the hint index; expansion starts once the storage
  // below is loaded (struct sets the flag on every exit path).
  XdrLoadHints(edram_fragment_shader_interlock);
  struct XdrExpandGuard {
    bool& flag;
    ~XdrExpandGuard() { flag = true; }
  } xdr_expand_guard{xdr_expand_hints_};

  // Read the pipeline descriptions and collect the shader modifications they
  // need.
  std::vector<PipelineStoredDescription> pipeline_stored_descriptions;
  // <Shader hash, modification bits>.
  std::set<std::pair<uint64_t, uint64_t>> shader_translations_needed;
  auto pipeline_storage_file_path =
      shader_storage_shareable_root /
      fmt::format("{:08X}.{}.vulkan.xpso", title_id,
                  edram_fragment_shader_interlock ? "fsi" : "rt");
  pipeline_storage_file_ =
      xe::filesystem::OpenFile(pipeline_storage_file_path, "a+b");
  if (!pipeline_storage_file_) {
    XELOGE(
        "XDR: shader storage: failed to open {}, persistent shader storage "
        "disabled",
        xe::path_to_utf8(pipeline_storage_file_path));
    return;
  }
  pipeline_storage_file_flush_needed_ = false;
  struct {
    uint32_t magic;
    uint32_t magic_api;
    uint32_t version;
    uint32_t modification_version;
    uint32_t description_size;
  } pipeline_storage_file_header, pipeline_storage_file_header_expected;
  // 'XEPS', then 'VKFI' or 'VKRT'.
  pipeline_storage_file_header_expected.magic = 0x53504558;
  pipeline_storage_file_header_expected.magic_api =
      edram_fragment_shader_interlock ? 0x49464B56 : 0x54524B56;
  pipeline_storage_file_header_expected.version = kPipelineStorageVersion;
  pipeline_storage_file_header_expected.modification_version =
      SpirvShaderTranslator::Modification::kVersion;
  pipeline_storage_file_header_expected.description_size =
      uint32_t(sizeof(PipelineDescription));
  size_t pipelines_unsupported = 0;
  if (fread(&pipeline_storage_file_header, sizeof(pipeline_storage_file_header),
            1, pipeline_storage_file_) &&
      !std::memcmp(&pipeline_storage_file_header,
                   &pipeline_storage_file_header_expected,
                   sizeof(pipeline_storage_file_header))) {
    xe::filesystem::Seek(pipeline_storage_file_, 0, SEEK_END);
    int64_t pipeline_storage_told_end =
        xe::filesystem::Tell(pipeline_storage_file_);
    size_t pipeline_storage_told_count =
        size_t(pipeline_storage_told_end >=
                       int64_t(sizeof(pipeline_storage_file_header))
                   ? (uint64_t(pipeline_storage_told_end) -
                      sizeof(pipeline_storage_file_header)) /
                         sizeof(PipelineStoredDescription)
                   : 0);
    if (pipeline_storage_told_count &&
        xe::filesystem::Seek(pipeline_storage_file_,
                             int64_t(sizeof(pipeline_storage_file_header)),
                             SEEK_SET)) {
      pipeline_stored_descriptions.resize(pipeline_storage_told_count);
      pipeline_stored_descriptions.resize(
          fread(pipeline_stored_descriptions.data(),
                sizeof(PipelineStoredDescription), pipeline_storage_told_count,
                pipeline_storage_file_));
      for (size_t i = 0; i < pipeline_stored_descriptions.size(); ++i) {
        const PipelineStoredDescription& pipeline_stored_description =
            pipeline_stored_descriptions[i];
        // Validate file integrity, stop and truncate the stream if data is
        // corrupted (for instance, a write cut off by the end of the process).
        if (pipeline_stored_description.description.GetHash() !=
            pipeline_stored_description.description_hash) {
          pipeline_stored_descriptions.resize(i);
          break;
        }
        // Pipelines needing features this device lacks stay in the file (so
        // it stays shareable between devices), but are not created.
        if (!ArePipelineRequirementsMet(
                pipeline_stored_description.description)) {
          ++pipelines_unsupported;
          continue;
        }
        shader_translations_needed.emplace(
            pipeline_stored_description.description.vertex_shader_hash,
            pipeline_stored_description.description.vertex_shader_modification);
        if (pipeline_stored_description.description.pixel_shader_hash) {
          shader_translations_needed.emplace(
              pipeline_stored_description.description.pixel_shader_hash,
              pipeline_stored_description.description
                  .pixel_shader_modification);
        }
      }
    }
  }

  // Read the guest shaders (the same file format as Direct3D 12's).
  uint64_t shader_storage_initialization_start =
      xe::Clock::QueryHostTickCount();
  auto shader_storage_file_path =
      shader_storage_shareable_root / fmt::format("{:08X}.xsh", title_id);
  shader_storage_file_ =
      xe::filesystem::OpenFile(shader_storage_file_path, "a+b");
  if (!shader_storage_file_) {
    XELOGE(
        "XDR: shader storage: failed to open {}, persistent shader storage "
        "disabled",
        xe::path_to_utf8(shader_storage_file_path));
    fclose(pipeline_storage_file_);
    pipeline_storage_file_ = nullptr;
    return;
  }
  ++shader_storage_index_;
  shader_storage_file_flush_needed_ = false;
  struct {
    uint32_t magic;
    uint32_t version_swapped;
  } shader_storage_file_header;
  // 'XESH'.
  const uint32_t shader_storage_magic = 0x48534558;
  size_t shaders_loaded = 0, translations_done = 0, translations_failed = 0;
  if (fread(&shader_storage_file_header, sizeof(shader_storage_file_header), 1,
            shader_storage_file_) &&
      shader_storage_file_header.magic == shader_storage_magic &&
      xe::byte_swap(shader_storage_file_header.version_swapped) ==
          ShaderStoredHeader::kVersion) {
    uint64_t shader_storage_valid_bytes = sizeof(shader_storage_file_header);
    // Load the shaders written by previous executions until the end of the
    // file or until a corrupted one is found (shaders_ is only modified on
    // this thread).
    std::vector<VulkanShader*> shaders_to_translate;
    ShaderStoredHeader shader_header;
    std::vector<uint32_t> ucode_dwords;
    ucode_dwords.reserve(0xFFFF);
    while (true) {
      if (!fread(&shader_header, sizeof(shader_header), 1,
                 shader_storage_file_)) {
        break;
      }
      size_t ucode_byte_count =
          shader_header.ucode_dword_count * sizeof(uint32_t);
      ucode_dwords.resize(shader_header.ucode_dword_count);
      if (shader_header.ucode_dword_count &&
          !fread(ucode_dwords.data(), ucode_byte_count, 1,
                 shader_storage_file_)) {
        break;
      }
      uint64_t ucode_data_hash =
          XXH3_64bits(ucode_dwords.data(), ucode_byte_count);
      if (shader_header.ucode_data_hash != ucode_data_hash) {
        // Validation failed.
        break;
      }
      shader_storage_valid_bytes += sizeof(shader_header) + ucode_byte_count;
      VulkanShader* shader =
          LoadShader(shader_header.type, ucode_dwords.data(),
                     shader_header.ucode_dword_count, ucode_data_hash);
      if (shader->ucode_storage_index() == shader_storage_index_) {
        // Appeared twice in this file - translate only once.
        continue;
      }
      // Loaded from the current storage - don't write again.
      shader->set_ucode_storage_index(shader_storage_index_);
      shaders_to_translate.push_back(shader);
    }
    shaders_loaded = shaders_to_translate.size();

    // Translate the needed modifications of every shader on all cores. Each
    // shader is handled by one thread; the translator and the disassembly
    // buffer are per thread.
    std::atomic<size_t> next_shader_index(0);
    std::mutex failed_mutex;
    std::vector<VulkanShader::VulkanTranslation*> failed_translations;
    std::atomic<size_t> translations_done_atomic(0);
    auto translation_thread_function = [&]() {
      // XeniaDestiny: with the draw resolution scale, like shader_translator_
      // (Initialize) - otherwise every shader loaded from the storage was
      // translated for scale 1 (ps_param_gen not divided by the scale), which
      // broke Destiny's half / quarter-resolution and lighting passes at 2x.
      SpirvShaderTranslator translator(
          SpirvShaderTranslator::Features(vulkan_device),
          render_target_cache_.msaa_2x_attachments_supported(),
          render_target_cache_.msaa_2x_no_attachments_supported(),
          edram_fragment_shader_interlock,
          render_target_cache_.draw_resolution_scale_x(),
          render_target_cache_.draw_resolution_scale_y());
      StringBuffer ucode_disasm_buffer;
      while (true) {
        size_t shader_index = next_shader_index.fetch_add(1);
        if (shader_index >= shaders_to_translate.size()) {
          return;
        }
        VulkanShader* shader = shaders_to_translate[shader_index];
        uint64_t ucode_data_hash = shader->ucode_data_hash();
        auto modification_it = shader_translations_needed.lower_bound(
            std::make_pair(ucode_data_hash, uint64_t(0)));
        if (modification_it == shader_translations_needed.end() ||
            modification_it->first != ucode_data_hash) {
          // Stored, but no stored pipeline uses it (yet).
          continue;
        }
        shader->AnalyzeUcode(ucode_disasm_buffer);
        for (; modification_it != shader_translations_needed.end() &&
               modification_it->first == ucode_data_hash;
             ++modification_it) {
          auto translation = static_cast<VulkanShader::VulkanTranslation*>(
              shader->GetOrCreateTranslation(modification_it->second));
          if (translation->is_translated()) {
            continue;
          }
          if (TranslateAnalyzedShader(translator, *translation)) {
            translations_done_atomic.fetch_add(1);
          } else {
            std::lock_guard<std::mutex> lock(failed_mutex);
            failed_translations.push_back(translation);
          }
        }
      }
    };
    {
      std::vector<std::unique_ptr<xe::threading::Thread>> threads;
      size_t threads_needed = std::min(size_t(thread_count),
                                       shaders_to_translate.size());
      for (size_t i = 0; i < threads_needed; ++i) {
        auto thread =
            xe::threading::Thread::Create({}, translation_thread_function);
        assert_not_null(thread);
        thread->set_name("Vulkan Shader Storage");
        threads.push_back(std::move(thread));
      }
      for (auto& thread : threads) {
        xe::threading::Wait(thread.get(), false);
      }
    }
    translations_done = translations_done_atomic.load();
    translations_failed = failed_translations.size();
    // Remove failed translations, so they are retried (and fail visibly) when
    // the game uses them.
    for (VulkanShader::VulkanTranslation* translation : failed_translations) {
      auto& shader = static_cast<VulkanShader&>(translation->shader());
      shader.DestroyTranslation(translation->modification());
    }
    xe::filesystem::TruncateStdioFile(shader_storage_file_,
                                      shader_storage_valid_bytes);
  } else {
    xe::filesystem::TruncateStdioFile(shader_storage_file_, 0);
    shader_storage_file_header.magic = shader_storage_magic;
    shader_storage_file_header.version_swapped =
        xe::byte_swap(ShaderStoredHeader::kVersion);
    fwrite(&shader_storage_file_header, sizeof(shader_storage_file_header), 1,
           shader_storage_file_);
  }
  uint64_t shader_storage_translation_ms =
      (xe::Clock::QueryHostTickCount() - shader_storage_initialization_start) *
      1000 / xe::Clock::QueryHostTickFrequency();
  XELOGI(
      "XDR: shader storage: {} shaders loaded, {} translations made, {} failed, "
      "in {} ms ({} threads)",
      shaders_loaded, translations_done, translations_failed,
      shader_storage_translation_ms, thread_count);

  // Create the stored pipelines.
  if (!pipeline_stored_descriptions.empty()) {
    uint64_t pipeline_creation_start = xe::Clock::QueryHostTickCount();
    std::vector<PipelineCreationArguments> pipelines_to_create;
    pipelines_to_create.reserve(pipeline_stored_descriptions.size());
    size_t pipelines_skipped = 0;
    for (const PipelineStoredDescription& pipeline_stored_description :
         pipeline_stored_descriptions) {
      const PipelineDescription& description =
          pipeline_stored_description.description;
      if (!ArePipelineRequirementsMet(description) ||
          pipelines_.find(description) != pipelines_.end()) {
        continue;
      }
      auto vertex_shader_it = shaders_.find(description.vertex_shader_hash);
      if (vertex_shader_it == shaders_.end()) {
        ++pipelines_skipped;
        continue;
      }
      auto vertex_shader = static_cast<VulkanShader::VulkanTranslation*>(
          vertex_shader_it->second->GetTranslation(
              description.vertex_shader_modification));
      if (!vertex_shader || !vertex_shader->is_translated() ||
          !vertex_shader->is_valid()) {
        ++pipelines_skipped;
        continue;
      }
      VulkanShader::VulkanTranslation* pixel_shader = nullptr;
      if (description.pixel_shader_hash) {
        auto pixel_shader_it = shaders_.find(description.pixel_shader_hash);
        if (pixel_shader_it == shaders_.end()) {
          ++pipelines_skipped;
          continue;
        }
        pixel_shader = static_cast<VulkanShader::VulkanTranslation*>(
            pixel_shader_it->second->GetTranslation(
                description.pixel_shader_modification));
        if (!pixel_shader || !pixel_shader->is_translated() ||
            !pixel_shader->is_valid()) {
          ++pipelines_skipped;
          continue;
        }
      }
      const PipelineLayoutProvider* pipeline_layout =
          GetPipelineLayoutForShaders(vertex_shader, pixel_shader);
      PipelineCreationArguments creation_arguments;
      if (!pipeline_layout ||
          !PrepareCreationArguments(description, vertex_shader, pixel_shader,
                                    creation_arguments)) {
        ++pipelines_skipped;
        continue;
      }
      creation_arguments.pipeline =
          &*pipelines_.emplace(description, Pipeline(pipeline_layout)).first;
      pipelines_to_create.push_back(creation_arguments);
    }
    // EnsurePipelineCreated only writes the pipeline handle of its own entry,
    // and pipelines_ isn't modified while the threads run.
    std::atomic<size_t> next_pipeline_index(0);
    auto creation_thread_function = [&]() {
      while (true) {
        size_t pipeline_index = next_pipeline_index.fetch_add(1);
        if (pipeline_index >= pipelines_to_create.size()) {
          return;
        }
        EnsurePipelineCreated(pipelines_to_create[pipeline_index]);
      }
    };
    {
      std::vector<std::unique_ptr<xe::threading::Thread>> threads;
      size_t threads_needed =
          std::min(size_t(thread_count), pipelines_to_create.size());
      for (size_t i = 0; i < threads_needed; ++i) {
        auto thread =
            xe::threading::Thread::Create({}, creation_thread_function);
        assert_not_null(thread);
        thread->set_name("Vulkan Pipeline Storage");
        threads.push_back(std::move(thread));
      }
      for (auto& thread : threads) {
        xe::threading::Wait(thread.get(), false);
      }
    }
    // Drop the entries that failed, so ConfigurePipeline retries them instead
    // of returning a null pipeline.
    size_t pipelines_failed = 0;
    for (const PipelineCreationArguments& creation_arguments :
         pipelines_to_create) {
      if (creation_arguments.pipeline->second.pipeline == VK_NULL_HANDLE) {
        // Copy - the key must not be a reference into the erased node.
        PipelineDescription failed_description(
            creation_arguments.pipeline->first);
        pipelines_.erase(failed_description);
        ++pipelines_failed;
      }
    }
    XELOGI(
        "XDR: shader storage: {} pipelines created, {} failed, {} skipped, {} "
        "unsupported by the device, in {} ms ({} threads)",
        pipelines_to_create.size() - pipelines_failed, pipelines_failed,
        pipelines_skipped, pipelines_unsupported,
        (xe::Clock::QueryHostTickCount() - pipeline_creation_start) * 1000 /
            xe::Clock::QueryHostTickFrequency(),
        thread_count);
    // If any pipeline descriptions were corrupted (or the whole file has excess
    // bytes in the end), truncate to the last valid pipeline description.
    xe::filesystem::TruncateStdioFile(
        pipeline_storage_file_,
        uint64_t(sizeof(pipeline_storage_file_header) +
                 sizeof(PipelineStoredDescription) *
                     pipeline_stored_descriptions.size()));
  } else {
    xe::filesystem::TruncateStdioFile(pipeline_storage_file_, 0);
    fwrite(&pipeline_storage_file_header_expected,
           sizeof(pipeline_storage_file_header_expected), 1,
           pipeline_storage_file_);
  }

  shader_storage_cache_root_ = cache_root;
  shader_storage_title_id_ = title_id;

  // Start the storage writing thread.
  storage_write_flush_shaders_ = false;
  storage_write_flush_pipelines_ = false;
  storage_write_thread_shutdown_ = false;
  storage_write_thread_ =
      xe::threading::Thread::Create({}, [this]() { StorageWriteThread(); });
  assert_not_null(storage_write_thread_);
  storage_write_thread_->set_name("Vulkan Storage writer");
}

void VulkanPipelineCache::ShutdownShaderStorage() {
  if (storage_write_thread_) {
    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      storage_write_thread_shutdown_ = true;
    }
    storage_write_request_cond_.notify_all();
    xe::threading::Wait(storage_write_thread_.get(), false);
    storage_write_thread_.reset();
  }
  storage_write_shader_queue_.clear();
  storage_write_pipeline_queue_.clear();

  if (pipeline_storage_file_) {
    fclose(pipeline_storage_file_);
    pipeline_storage_file_ = nullptr;
    pipeline_storage_file_flush_needed_ = false;
  }

  if (shader_storage_file_) {
    fclose(shader_storage_file_);
    shader_storage_file_ = nullptr;
    shader_storage_file_flush_needed_ = false;
  }

  shader_storage_cache_root_.clear();
  shader_storage_title_id_ = 0;
}

void VulkanPipelineCache::EndSubmission() {
  translation_budget_used_ticks_ = 0;  // XeniaDestiny (vulkan_async_shaders)
  XdrPump();
  if (xdr_draws_deferred_) {
    static uint64_t xdr_deferred_logged = 0;
    if (xdr_draws_deferred_ - xdr_deferred_logged >= 2000 || (xdr_deferred_logged == 0 && xdr_draws_deferred_ >= 1)) {
      XELOGI("XDR: shaders: {} draws deferred so far while their shaders were translated ({} translations on creation threads)",
             xdr_draws_deferred_, xdr_translations_async_);
      xdr_deferred_logged = xdr_draws_deferred_;
    }
  }
  if (shader_storage_file_flush_needed_ ||
      pipeline_storage_file_flush_needed_) {
    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      if (shader_storage_file_flush_needed_) {
        storage_write_flush_shaders_ = true;
      }
      if (pipeline_storage_file_flush_needed_) {
        storage_write_flush_pipelines_ = true;
      }
    }
    storage_write_request_cond_.notify_one();
    shader_storage_file_flush_needed_ = false;
    pipeline_storage_file_flush_needed_ = false;
  }
  if (!creation_threads_.empty() && creation_queued_in_submission_) {
    // XeniaDestiny: as the Direct3D 12 backend - help with what's left in the
    // queue, then await the creation of all queued pipelines.
    uint64_t wait_start = xe::Clock::QueryHostTickCount();
    if (cvars::vulkan_pipeline_wait_ms >= 0) {
      // XeniaDestiny: bounded - help until the deadline, wait for the rest
      // until the deadline, then go on; draws whose pipeline is still being
      // created are skipped (DeferredCommandBuffer, kXdrBindPipelineHandle).
      uint64_t freq = xe::Clock::QueryHostTickFrequency();
      uint64_t deadline =
          wait_start + freq * uint64_t(cvars::vulkan_pipeline_wait_ms) / 1000;
      // No help on this thread: one vkCreateGraphicsPipelines can take ~60 ms
      // (NVIDIA, FINDINGS X598), which would hold every frame of a backlog
      // (10 fps entering the Grottos on the laptop, 2026-10-16). Only wait.
      uint64_t now = xe::Clock::QueryHostTickCount();
      bool busy;
      {
        std::lock_guard<std::mutex> lock(creation_request_lock_);
        busy = creation_threads_busy_ != 0 || !creation_queue_.empty() ||
               (xdr_wait_hint_inflight_ && !xdr_hint_inflight_.empty());
        if (busy) {
          creation_completion_event_->Reset();
          creation_completion_set_event_ = true;
        }
      }
      if (busy && now < deadline) {
        creation_request_cond_.notify_one();
        xe::threading::Wait(creation_completion_event_.get(), false,
                            std::chrono::milliseconds((deadline - now) * 1000 / freq));
      }
      size_t left;
      {
        std::lock_guard<std::mutex> lock(creation_request_lock_);
        left = creation_queue_.size() + creation_threads_busy_ +
               (xdr_wait_hint_inflight_ ? xdr_hint_inflight_.size() : 0);
      }
      xdr_wait_hint_inflight_ = false;
      XdrFrame().pipeline_wait_ticks += xe::Clock::QueryHostTickCount() - wait_start;
      if (left) {
        static uint64_t xdr_late_submissions = 0;
        ++xdr_late_submissions;
        if (xdr_late_submissions <= 20 || xdr_late_submissions % 100 == 0) {
          XELOGI("XDR: pipelines: {} of {} queued still being created after {} ms; their draws skip this submission (#{})",
                 left, creation_queued_in_submission_, cvars::vulkan_pipeline_wait_ms, xdr_late_submissions);
        }
      }
      creation_queued_in_submission_ = 0;
      return;
    }
    CreateQueuedPipelinesOnProcessorThread();
    bool await_creation_completion_event;
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      // The creation queue is already empty (the processor thread worked on
      // creating the leftover pipelines), so only check if there are threads
      // with pipelines currently being created.
      await_creation_completion_event =
          creation_threads_busy_ != 0 ||
          (xdr_wait_hint_inflight_ && !xdr_hint_inflight_.empty());
      xdr_wait_hint_inflight_ = false;
      if (await_creation_completion_event) {
        creation_completion_event_->Reset();
        creation_completion_set_event_ = true;
      }
    }
    if (await_creation_completion_event) {
      creation_request_cond_.notify_one();
      xe::threading::Wait(creation_completion_event_.get(), false);
    }
    XdrFrame().pipeline_wait_ticks += xe::Clock::QueryHostTickCount() - wait_start;
    uint64_t wait_ms = (xe::Clock::QueryHostTickCount() - wait_start) * 1000 /
                       xe::Clock::QueryHostTickFrequency();
    if (wait_ms >= 50) {
      XELOGI(
          "XDR: pipelines: {} queued in the submission, its end waited {} ms "
          "for them ({} threads)",
          creation_queued_in_submission_, wait_ms, creation_threads_.size());
    }
    creation_queued_in_submission_ = 0;
  }
}

// XeniaDestiny: as PipelineCache::CreationThread of the Direct3D 12 backend.
void VulkanPipelineCache::CreationThread(size_t thread_index) {
  // XeniaDestiny (vulkan_async_shaders): this thread's own translator (the
  // translator is not thread-safe), made on the first translation.
  std::unique_ptr<SpirvShaderTranslator> translator;
  while (true) {
    PipelineCreationArguments pipeline_to_create;
    VulkanShader::VulkanTranslation* translation_to_do = nullptr;
    bool xdr_hint_task = false;

    // Check if need to shut down or set the completion event and dequeue the
    // pipeline if there is any.
    {
      std::unique_lock<std::mutex> lock(creation_request_lock_);
      if (thread_index < creation_threads_shutdown_from_ &&
          !translation_queue_.empty()) {
        translation_to_do = translation_queue_.front();
        translation_queue_.pop_front();
      } else if (thread_index >= creation_threads_shutdown_from_ ||
          creation_queue_.empty()) {
        if (creation_completion_set_event_ && creation_threads_busy_ == 0 &&
            xdr_hint_inflight_.empty()) {
          // Last pipeline in the queue created - signal the event if requested.
          creation_completion_set_event_ = false;
          creation_completion_event_->Set();
        }
        if (thread_index >= creation_threads_shutdown_from_) {
          return;
        }
        // XeniaDestiny (SC-B): nothing a draw asked for is waiting - build a
        // hinted translation or pipeline ahead. Hinted pipelines are not counted
        // as busy: a submission's end never waits for them.
        // At most xdr_hint_cap_ (threads - 1) at once: one creation thread stays
        // free for draw-requested work.
        if (xdr_hint_running_ < xdr_hint_cap_ &&
            !xdr_hint_translation_queue_.empty()) {
          translation_to_do = xdr_hint_translation_queue_.begin()->second;
          xdr_hint_translation_queue_.erase(xdr_hint_translation_queue_.begin());
          xdr_hint_task = true;
          ++xdr_hint_running_;
        } else if (xdr_hint_running_ < xdr_hint_cap_ &&
                   !xdr_hint_creation_queue_.empty()) {
          pipeline_to_create = xdr_hint_creation_queue_.begin()->second;
          xdr_hint_creation_queue_.erase(xdr_hint_creation_queue_.begin());
          xdr_hint_inflight_.insert(pipeline_to_create.pipeline);
          xdr_hint_task = true;
          ++xdr_hint_running_;
        } else {
          creation_request_cond_.wait(lock);
          continue;
        }
      }
      // Take the pipeline from the queue and increment the busy thread count
      // until the pipeline is created - other threads must be able to dequeue
      // requests, but can't set the completion event until the pipelines are
      // fully created (rather than just started creating).
      if (!translation_to_do && !xdr_hint_task) {
        pipeline_to_create = creation_queue_.front();
        creation_queue_.pop_front();
        ++creation_threads_busy_;
      }
    }

    if (xdr_hint_task && !translation_to_do) {
      EnsurePipelineCreated(pipeline_to_create);
      if (pipeline_to_create.pipeline->second.pipeline != VK_NULL_HANDLE) {
        ++xdr_hint_pipelines_ahead_;
      }
      {
        std::lock_guard<std::mutex> lock(creation_request_lock_);
        xdr_hint_inflight_.erase(pipeline_to_create.pipeline);
        --xdr_hint_running_;
        if (creation_completion_set_event_ && creation_threads_busy_ == 0 &&
            xdr_hint_inflight_.empty()) {
          creation_completion_set_event_ = false;
          creation_completion_event_->Set();
        }
      }
      continue;
    }

    if (translation_to_do) {
      // XeniaDestiny (vulkan_async_shaders): the SPIR-V of an analyzed shader;
      // the draws needing it are skipped until it leaves the pending set.
      if (!translator) {
        translator = std::make_unique<SpirvShaderTranslator>(
            SpirvShaderTranslator::Features(command_processor_.GetVulkanDevice()),
            render_target_cache_.msaa_2x_attachments_supported(),
            render_target_cache_.msaa_2x_no_attachments_supported(),
            render_target_cache_.GetPath() ==
                RenderTargetCache::Path::kPixelShaderInterlock,
            render_target_cache_.draw_resolution_scale_x(),
            render_target_cache_.draw_resolution_scale_y());
      }
      if (!TranslateAnalyzedShader(*translator, *translation_to_do)) {
        XELOGE("XDR: shaders: {:016X} translation failed on a creation thread",
               translation_to_do->shader().ucode_data_hash());
      } else if (xdr_hint_task) {
        ++xdr_hint_translations_ahead_;
      }
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      translation_pending_.erase(translation_to_do);
      if (xdr_hint_task) {
        --xdr_hint_running_;
      }
      continue;
    }

    // Writes only the VkPipeline of its own entry (VK_NULL_HANDLE stays there
    // if the creation fails; the draws binding it are skipped then).
    EnsurePipelineCreated(pipeline_to_create);

    // Pipeline created - the thread is not busy anymore, safe to set the
    // completion event if needed (at the next iteration, or in some other
    // thread).
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      --creation_threads_busy_;
    }
  }
}

void VulkanPipelineCache::CreateQueuedPipelinesOnProcessorThread(uint64_t deadline_ticks) {
  assert_false(creation_threads_.empty());
  while (true) {
    // XeniaDestiny: a bounded help (vulkan_pipeline_wait_ms) stops at the deadline.
    if (deadline_ticks && xe::Clock::QueryHostTickCount() >= deadline_ticks) {
      break;
    }
    PipelineCreationArguments pipeline_to_create;
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      if (creation_queue_.empty()) {
        break;
      }
      pipeline_to_create = creation_queue_.front();
      creation_queue_.pop_front();
    }
    EnsurePipelineCreated(pipeline_to_create);
  }
}

// XeniaDestiny (SC-B, PLAN_SHADERS): pipeline hints, shader intake, counters.
void VulkanPipelineCache::XdrLoadHints(bool edram_fragment_shader_interlock) {
  if (xdr_hints_active_ || cvars::vulkan_pipeline_hints.empty()) {
    return;
  }
  const std::string& path_string = cvars::vulkan_pipeline_hints;
  FILE* file = xe::filesystem::OpenFile(xe::to_path(path_string), "rb");
  if (!file) {
    XELOGE("XDR: hints: failed to open {}", path_string);
    return;
  }
  // The header and records are the shader store's own (InitializeShaderStorage).
  struct {
    uint32_t magic;
    uint32_t magic_api;
    uint32_t version;
    uint32_t modification_version;
    uint32_t description_size;
  } header, expected;
  expected.magic = 0x53504558;  // 'XEPS'
  expected.magic_api = edram_fragment_shader_interlock ? 0x49464B56 : 0x54524B56;
  expected.version = kPipelineStorageVersion;
  expected.modification_version = SpirvShaderTranslator::Modification::kVersion;
  expected.description_size = uint32_t(sizeof(PipelineDescription));
  if (!fread(&header, sizeof(header), 1, file) ||
      std::memcmp(&header, &expected, sizeof(header))) {
    XELOGE("XDR: hints: {} is not a pipeline description file of this build "
           "(header mismatch)", path_string);
    fclose(file);
    return;
  }
  std::vector<PipelineStoredDescription> records;
  {
    xe::filesystem::Seek(file, 0, SEEK_END);
    int64_t end = xe::filesystem::Tell(file);
    size_t count = size_t(end >= int64_t(sizeof(header))
                              ? (uint64_t(end) - sizeof(header)) /
                                    sizeof(PipelineStoredDescription)
                              : 0);
    xe::filesystem::Seek(file, int64_t(sizeof(header)), SEEK_SET);
    records.resize(count);
    records.resize(fread(records.data(), sizeof(PipelineStoredDescription),
                         count, file));
  }
  fclose(file);
  std::unordered_set<uint64_t> seen, shader_hashes;
  size_t invalid = 0, unsupported = 0;
  for (const PipelineStoredDescription& record : records) {
    if (record.description.GetHash() != record.description_hash) {
      ++invalid;
      continue;
    }
    if (!ArePipelineRequirementsMet(record.description)) {
      ++unsupported;
      continue;
    }
    if (!seen.insert(record.description_hash).second) {
      continue;
    }
    uint32_t index = uint32_t(xdr_hint_descriptions_.size());
    xdr_hint_descriptions_.push_back(record.description);
    xdr_hint_by_shader_[record.description.vertex_shader_hash].push_back(index);
    shader_hashes.insert(record.description.vertex_shader_hash);
    if (record.description.pixel_shader_hash) {
      xdr_hint_by_shader_[record.description.pixel_shader_hash].push_back(
          index);
      shader_hashes.insert(record.description.pixel_shader_hash);
    }
  }
  xdr_hint_queued_.assign(xdr_hint_descriptions_.size(), 0);
  xdr_hints_active_ = !xdr_hint_descriptions_.empty() && !creation_threads_.empty();
  XELOGI("XDR: hints: {} descriptions loaded from {} ({} shaders referenced)",
         xdr_hint_descriptions_.size(), path_string, shader_hashes.size());
  if (invalid || unsupported || creation_threads_.empty()) {
    XELOGI("XDR: hints: {} invalid records, {} unsupported by the device{}",
           invalid, unsupported,
           creation_threads_.empty() ? "; no creation threads, hints off" : "");
  }
}

void VulkanPipelineCache::XdrOnShaderLoaded(const VulkanShader& shader) {
  auto it = xdr_hint_by_shader_.find(shader.ucode_data_hash());
  if (it == xdr_hint_by_shader_.end()) {
    return;
  }
  for (uint32_t index : it->second) {
    if (xdr_hint_queued_[index]) {
      continue;
    }
    const PipelineDescription& d = xdr_hint_descriptions_[index];
    // The other shader has to be known (the pair is queued when the second one
    // arrives).
    uint64_t other = d.vertex_shader_hash == shader.ucode_data_hash()
                         ? d.pixel_shader_hash
                         : d.vertex_shader_hash;
    if (other && shaders_.find(other) == shaders_.end()) {
      // Captured by the hook but not loaded yet: load the partner now.
      auto cap = xdr_captured_.find(other);
      if (cap == xdr_captured_.end()) {
        continue;
      }
      LoadShader(cap->second.type,
                 reinterpret_cast<const uint32_t*>(cap->second.ucode.data()),
                 uint32_t(cap->second.ucode.size() / sizeof(uint32_t)), other);
      if (shaders_.find(other) == shaders_.end() || xdr_hint_queued_[index]) {
        continue;
      }
    }
    xdr_hint_queued_[index] = 1;
    xdr_hint_candidates_.insert(index);
  }
}

void VulkanPipelineCache::XdrPumpHints() {
  if (xdr_hint_candidates_.empty() && xdr_hint_jobs_.empty()) {
    return;
  }
  uint64_t freq = xe::Clock::QueryHostTickFrequency();
  uint64_t deadline = xe::Clock::QueryHostTickCount() + freq / 1000;
  bool notify = false;
  // Candidates: analysis (processor thread only) and the translation requests.
  while (!xdr_hint_candidates_.empty() &&
         xe::Clock::QueryHostTickCount() < deadline) {
    uint32_t index = *xdr_hint_candidates_.begin();
    xdr_hint_candidates_.erase(xdr_hint_candidates_.begin());
    const PipelineDescription& d = xdr_hint_descriptions_[index];
    if (pipelines_.find(d) != pipelines_.end()) {
      continue;
    }
    auto vs_it = shaders_.find(d.vertex_shader_hash);
    if (vs_it == shaders_.end()) {
      continue;
    }
    VulkanShader::VulkanTranslation* pt = nullptr;
    VulkanShader* ps = nullptr;
    if (d.pixel_shader_hash) {
      auto ps_it = shaders_.find(d.pixel_shader_hash);
      if (ps_it == shaders_.end()) {
        continue;
      }
      ps = ps_it->second;
    }
    VulkanShader* vs = vs_it->second;
    if (!vs->is_ucode_analyzed()) {
      vs->AnalyzeUcode(ucode_disasm_buffer_);
    }
    if (ps) {
      if (!ps->is_ucode_analyzed()) {
        ps->AnalyzeUcode(ucode_disasm_buffer_);
      }
      pt = static_cast<VulkanShader::VulkanTranslation*>(
          ps->GetOrCreateTranslation(d.pixel_shader_modification));
    }
    auto vt = static_cast<VulkanShader::VulkanTranslation*>(
        vs->GetOrCreateTranslation(d.vertex_shader_modification));
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      for (VulkanShader::VulkanTranslation* t : {vt, pt}) {
        if (t && !translation_pending_.count(t) && !t->is_translated()) {
          translation_pending_.insert(t);
          xdr_hint_translation_queue_.emplace(index, t);
          notify = true;
        }
      }
    }
    xdr_hint_jobs_[index] = {index, vt, pt};
  }
  if (notify) {
    creation_request_cond_.notify_all();
  }
  // Jobs: the pipeline, once both translations are done.
  size_t examine = std::min(xdr_hint_jobs_.size(), size_t(256));
  size_t queued = 0;
  auto job_it = xdr_hint_jobs_.begin();
  for (size_t i = 0; i < examine && job_it != xdr_hint_jobs_.end() &&
                     xe::Clock::QueryHostTickCount() < deadline;
       ++i) {
    auto current = job_it++;
    XdrHintJob job = current->second;
    bool pending;
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      pending = translation_pending_.count(job.vertex_shader) ||
                (job.pixel_shader && translation_pending_.count(job.pixel_shader));
    }
    if (pending) {
      continue;
    }
    xdr_hint_jobs_.erase(current);
    const PipelineDescription& d = xdr_hint_descriptions_[job.index];
    if (!job.vertex_shader->is_translated() || !job.vertex_shader->is_valid() ||
        (job.pixel_shader &&
         (!job.pixel_shader->is_translated() || !job.pixel_shader->is_valid())) ||
        pipelines_.find(d) != pipelines_.end()) {
      continue;
    }
    const PipelineLayoutProvider* pipeline_layout =
        GetPipelineLayoutForShaders(job.vertex_shader, job.pixel_shader);
    PipelineCreationArguments creation_arguments;
    if (!pipeline_layout ||
        !PrepareCreationArguments(d, job.vertex_shader, job.pixel_shader,
                                  creation_arguments)) {
      continue;
    }
    creation_arguments.pipeline =
        &*pipelines_.emplace(d, Pipeline(pipeline_layout)).first;
    creation_arguments.pipeline->second.xdr_ahead = true;
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      xdr_hint_creation_queue_.emplace(job.index, creation_arguments);
    }
    ++queued;
  }
  if (queued) {
    creation_request_cond_.notify_all();
  }
}

bool VulkanPipelineCache::XdrPromoteTranslationLocked(
    const VulkanShader::VulkanTranslation* t) {
  for (auto it = xdr_hint_translation_queue_.begin();
       it != xdr_hint_translation_queue_.end(); ++it) {
    if (it->second == t) {
      translation_queue_.push_front(it->second);
      xdr_hint_translation_queue_.erase(it);
      return true;
    }
  }
  return false;
}

bool VulkanPipelineCache::XdrPromotePipelineLocked(
    const std::pair<const PipelineDescription, Pipeline>* pipeline) {
  for (auto it = xdr_hint_creation_queue_.begin();
       it != xdr_hint_creation_queue_.end(); ++it) {
    if (it->second.pipeline == pipeline) {
      creation_queue_.push_front(it->second);
      xdr_hint_creation_queue_.erase(it);
      return true;
    }
  }
  return false;
}

void VulkanPipelineCache::XdrDrainIntake() {
  if (XdrIntake().Empty()) {
    return;
  }
  std::vector<XdrShaderIntakeItem> items;
  XdrIntake().Drain(items);
  constexpr size_t kCapturedCap = 64u << 20;
  for (XdrShaderIntakeItem& item : items) {
    if (shaders_.find(item.hash) != shaders_.end()) {
      continue;
    }
    if (xdr_hints_active_ && xdr_hint_by_shader_.count(item.hash)) {
      // A hinted shader: load it now (its pairs are expanded by LoadShader);
      // guest-endian bytes, as the hash was taken, LoadShader copies them.
      VulkanShader* shader = LoadShader(
          item.type, reinterpret_cast<const uint32_t*>(item.ucode.data()),
          uint32_t(item.ucode.size() / sizeof(uint32_t)), item.hash);
      (void)shader;
      continue;
    }
    // Not named by a hint: keep the microcode (a hinted partner loaded later
    // may need it, XdrOnShaderLoaded), never translate it.
    xdr_captured_bytes_ += item.ucode.size();
    xdr_captured_order_.push_back(item.hash);
    xdr_captured_[item.hash] = {item.type, std::move(item.ucode)};
    while (xdr_captured_bytes_ > kCapturedCap && !xdr_captured_order_.empty()) {
      auto old = xdr_captured_.find(xdr_captured_order_.front());
      xdr_captured_order_.pop_front();
      if (old != xdr_captured_.end()) {
        xdr_captured_bytes_ -= old->second.ucode.size();
        xdr_captured_.erase(old);
      }
    }
  }
}

void VulkanPipelineCache::XdrOnFirstUse(
    std::pair<const PipelineDescription, Pipeline>& pipeline) {
  pipeline.second.xdr_used = true;
  const PipelineDescription& d = pipeline.first;
  if (pipeline.second.xdr_ahead) {
    // Hint-created: only what a draw binds goes into the player's store.
    StorePipeline(d);
    auto vs = shaders_.find(d.vertex_shader_hash);
    if (vs != shaders_.end()) {
      StoreShaderIfNeeded(*vs->second);
    }
    auto ps = shaders_.find(d.pixel_shader_hash);
    if (d.pixel_shader_hash && ps != shaders_.end()) {
      StoreShaderIfNeeded(*ps->second);
    }
  }
  if (!xdr_use_log_tried_) {
    xdr_use_log_tried_ = true;
    if (!cvars::xdr_pipeline_use_log.empty()) {
      xdr_use_log_ = xe::filesystem::OpenFile(
          xe::to_path(cvars::xdr_pipeline_use_log), "a");
    }
  }
  if (xdr_use_log_ && xdr_use_log_lines_ < 50000) {
    ++xdr_use_log_lines_;
    std::fprintf(xdr_use_log_, "%llu\t%llu\t%016llX\t%d\n",
                 (unsigned long long)xe::Clock::QueryHostUptimeMillis(),
                 (unsigned long long)XdrFrame().swap,
                 (unsigned long long)d.GetHash(),
                 pipeline.second.xdr_ahead ? 1 : 0);
    std::fflush(xdr_use_log_);
  }
}

void VulkanPipelineCache::XdrLogCounters(bool final_line) {
  uint64_t now_ms = xe::Clock::QueryHostUptimeMillis();
  if (final_line || now_ms - xdr_last_draw_log_ms_ >= 10000) {
    if (xdr_draw_translations_ != xdr_draw_logged_translations_ ||
        xdr_draw_pipelines_ != xdr_draw_logged_pipelines_ ||
        (final_line && (xdr_draw_translations_ || xdr_draw_pipelines_))) {
      XELOGI("XDR: draw-time: {} translations, {} pipeline creations so far (swap {})",
             xdr_draw_translations_, xdr_draw_pipelines_, XdrFrame().swap);
      xdr_draw_logged_translations_ = xdr_draw_translations_;
      xdr_draw_logged_pipelines_ = xdr_draw_pipelines_;
    }
    xdr_last_draw_log_ms_ = now_ms;
  }
  if (xdr_hints_active_ && (final_line || now_ms - xdr_last_ahead_log_ms_ >= 30000)) {
    uint64_t p = xdr_hint_pipelines_ahead_.load();
    uint64_t t = xdr_hint_translations_ahead_.load();
    if (p != xdr_ahead_logged_pipelines_ || t != xdr_ahead_logged_translations_) {
      XELOGI("XDR: hints: {} pipelines created ahead, {} translations ahead (swap {})", p, t, XdrFrame().swap);
      xdr_ahead_logged_pipelines_ = p;
      xdr_ahead_logged_translations_ = t;
    }
    xdr_last_ahead_log_ms_ = now_ms;
  }
}

void VulkanPipelineCache::XdrPump() {
  XdrDrainIntake();
  XdrPumpHints();
  XdrLogCounters(false);
}

void VulkanPipelineCache::StoreShaderIfNeeded(Shader& shader) {
  if (!shader_storage_file_ ||
      shader.ucode_storage_index() == shader_storage_index_) {
    return;
  }
  shader.set_ucode_storage_index(shader_storage_index_);
  assert_not_null(storage_write_thread_);
  shader_storage_file_flush_needed_ = true;
  {
    std::lock_guard<std::mutex> lock(storage_write_request_lock_);
    storage_write_shader_queue_.push_back(&shader);
  }
  storage_write_request_cond_.notify_all();
}

void VulkanPipelineCache::StorePipeline(
    const PipelineDescription& description) {
  if (!pipeline_storage_file_) {
    return;
  }
  assert_not_null(storage_write_thread_);
  pipeline_storage_file_flush_needed_ = true;
  {
    std::lock_guard<std::mutex> lock(storage_write_request_lock_);
    PipelineStoredDescription& stored_description =
        storage_write_pipeline_queue_.emplace_back();
    stored_description.description_hash = description.GetHash();
    std::memcpy(&stored_description.description, &description,
                sizeof(description));
  }
  storage_write_request_cond_.notify_all();
}

void VulkanPipelineCache::StorageWriteThread() {
  ShaderStoredHeader shader_header;
  // Don't leak anything in unused bits.
  std::memset(&shader_header, 0, sizeof(shader_header));

  std::vector<uint32_t> ucode_guest_endian;
  ucode_guest_endian.reserve(0xFFFF);

  bool flush_shaders = false;
  bool flush_pipelines = false;

  while (true) {
    if (flush_shaders) {
      flush_shaders = false;
      assert_not_null(shader_storage_file_);
      fflush(shader_storage_file_);
    }
    if (flush_pipelines) {
      flush_pipelines = false;
      assert_not_null(pipeline_storage_file_);
      fflush(pipeline_storage_file_);
    }

    const Shader* shader = nullptr;
    PipelineStoredDescription pipeline_description;
    bool write_pipeline = false;
    {
      std::unique_lock<std::mutex> lock(storage_write_request_lock_);
      if (storage_write_thread_shutdown_) {
        // Write what is still queued before the files are closed.
        if (storage_write_shader_queue_.empty() &&
            storage_write_pipeline_queue_.empty()) {
          fflush(shader_storage_file_);
          fflush(pipeline_storage_file_);
          return;
        }
      }
      if (!storage_write_shader_queue_.empty()) {
        shader = storage_write_shader_queue_.front();
        storage_write_shader_queue_.pop_front();
      } else if (storage_write_flush_shaders_) {
        storage_write_flush_shaders_ = false;
        flush_shaders = true;
      }
      if (!storage_write_pipeline_queue_.empty()) {
        std::memcpy(&pipeline_description,
                    &storage_write_pipeline_queue_.front(),
                    sizeof(pipeline_description));
        storage_write_pipeline_queue_.pop_front();
        write_pipeline = true;
      } else if (storage_write_flush_pipelines_) {
        storage_write_flush_pipelines_ = false;
        flush_pipelines = true;
      }
      if (!shader && !write_pipeline) {
        if (!flush_shaders && !flush_pipelines) {
          storage_write_request_cond_.wait(lock);
        }
        continue;
      }
    }

    if (shader) {
      shader_header.ucode_data_hash = shader->ucode_data_hash();
      shader_header.ucode_dword_count = shader->ucode_dword_count();
      shader_header.type = shader->type();
      assert_not_null(shader_storage_file_);
      fwrite(&shader_header, sizeof(shader_header), 1, shader_storage_file_);
      if (shader_header.ucode_dword_count) {
        ucode_guest_endian.resize(shader_header.ucode_dword_count);
        // Need to swap because the hash is calculated for the shader with guest
        // endianness.
        xe::copy_and_swap(ucode_guest_endian.data(), shader->ucode_dwords(),
                          shader_header.ucode_dword_count);
        fwrite(ucode_guest_endian.data(),
               shader_header.ucode_dword_count * sizeof(uint32_t), 1,
               shader_storage_file_);
      }
    }

    if (write_pipeline) {
      assert_not_null(pipeline_storage_file_);
      fwrite(&pipeline_description, sizeof(pipeline_description), 1,
             pipeline_storage_file_);
    }
  }
}

}  // namespace vulkan
}  // namespace gpu
}  // namespace xe
