/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_GPU_VULKAN_VULKAN_PIPELINE_STATE_CACHE_H_
#define XENIA_GPU_VULKAN_VULKAN_PIPELINE_STATE_CACHE_H_

#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <deque>
#include <map>
#include <set>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "xenia/base/hash.h"
#include "xenia/base/platform.h"
#include "xenia/base/threading.h"
#include "xenia/base/xxhash.h"
#include "xenia/gpu/primitive_processor.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/spirv_shader_translator.h"
#include "xenia/gpu/vulkan/vulkan_render_target_cache.h"
#include "xenia/gpu/vulkan/vulkan_shader.h"
#include "xenia/gpu/xenos.h"
#include "xenia/ui/vulkan/vulkan_api.h"

namespace xe {
namespace gpu {
namespace vulkan {

// XeniaDestiny: a pipeline handle written by a creation thread and read by the deferred command buffer's replay
// (vulkan_pipeline_wait_ms >= 0): acquire / release on both compilers (MSVC's volatile accesses are acquire / release on x64).
inline VkPipeline XdrLoadPipeline(const VkPipeline* p) {
#if XE_COMPILER_MSVC
  return *reinterpret_cast<const volatile VkPipeline*>(p);
#else
  return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
}
inline void XdrStorePipeline(VkPipeline* p, VkPipeline v) {
#if XE_COMPILER_MSVC
  *reinterpret_cast<volatile VkPipeline*>(p) = v;
#else
  __atomic_store_n(p, v, __ATOMIC_RELEASE);
#endif
}

class VulkanCommandProcessor;

// TODO(Triang3l): Create a common base for both the Vulkan and the Direct3D
// implementations.
class VulkanPipelineCache {
 public:
  static constexpr size_t kLayoutUIDEmpty = 0;

  class PipelineLayoutProvider {
   public:
    virtual ~PipelineLayoutProvider() {}
    virtual VkPipelineLayout GetPipelineLayout() const = 0;

   protected:
    PipelineLayoutProvider() = default;
  };

  VulkanPipelineCache(VulkanCommandProcessor& command_processor,
                      const RegisterFile& register_file,
                      VulkanRenderTargetCache& render_target_cache,
                      VkShaderStageFlags guest_shader_vertex_stages);
  ~VulkanPipelineCache();

  bool Initialize();
  void Shutdown();

  // XeniaDestiny: persistent shader / pipeline storage, as in the Direct3D 12
  // backend. Guest shader microcode (<cache_root>/shaders/shareable/
  // <title>.xsh, the same format as Direct3D 12's) and the descriptions of the
  // pipelines created from it (<title>.<rt|fsi>.vulkan.xpso) are appended as
  // they are first used; at the next launch every stored shader is translated
  // and every stored pipeline created on all cores before the title runs, so
  // content seen in an earlier session doesn't stall the command processor on
  // translation and pipeline creation again. Gated by --store_shaders.
  void InitializeShaderStorage(const std::filesystem::path& cache_root,
                               uint32_t title_id, bool blocking);
  void ShutdownShaderStorage();
  // Requests flushing of the storage files written since the last call.
  // XeniaDestiny: also creates the pipelines still queued for the creation
  // threads and waits until all of them exist - must be called before the
  // deferred command buffer that binds them is executed.
  void EndSubmission();

  VulkanShader* LoadShader(xenos::ShaderType shader_type,
                           const uint32_t* host_address, uint32_t dword_count,
                           uint32_t xdr_guest_address = 0);
  VulkanShader* LoadShader(xenos::ShaderType shader_type,
                           const uint32_t* host_address, uint32_t dword_count,
                           uint64_t data_hash, uint32_t xdr_guest_address = 0);
  // XeniaDestiny (SC-B): once per submission, command processor thread: drains
  // the shader intake, expands the pipeline hints (--vulkan_pipeline_hints) and
  // writes the "XDR: hints / draw-time" counter lines.
  void XdrPump();

  // Analyze shader microcode on the translator thread.
  void AnalyzeShaderUcode(Shader& shader) {
    shader.AnalyzeUcode(ucode_disasm_buffer_);
  }

  // Retrieves the shader modification for the current state. The shader must
  // have microcode analyzed.
  SpirvShaderTranslator::Modification GetCurrentVertexShaderModification(
      const Shader& shader,
      Shader::HostVertexShaderType host_vertex_shader_type,
      uint32_t interpolator_mask, bool ps_param_gen_used) const;
  SpirvShaderTranslator::Modification GetCurrentPixelShaderModification(
      const Shader& shader, uint32_t interpolator_mask,
      uint32_t param_gen_pos) const;

  bool EnsureShadersTranslated(VulkanShader::VulkanTranslation* vertex_shader,
                               VulkanShader::VulkanTranslation* pixel_shader);
  // XeniaDestiny: returns a deferred creation handle, as the Direct3D 12
  // backend does - the address of the pipeline's VkPipeline, which a creation
  // thread may still be writing. It must only be dereferenced after
  // EndSubmission (DeferredCommandBuffer::CmdXdrBindPipelineHandle), and holds
  // VK_NULL_HANDLE then if the creation failed. The address stays valid until
  // Shutdown.
  bool ConfigurePipeline(
      VulkanShader::VulkanTranslation* vertex_shader,
      VulkanShader::VulkanTranslation* pixel_shader,
      const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
      reg::RB_DEPTHCONTROL normalized_depth_control,
      uint32_t normalized_color_mask,
      VulkanRenderTargetCache::RenderPassKey render_pass_key,
      const VkPipeline*& pipeline_handle_out,
      const PipelineLayoutProvider*& pipeline_layout_out,
      bool xdr_create_now = false);

  // XeniaDestiny (vulkan_async_shaders): translations a draw needs, without
  // holding the frame. kReady = both translated (EnsureShadersTranslated's
  // true), kPending = at least one is being translated on a creation thread
  // (skip the draw this time), kFailed = EnsureShadersTranslated's false.
  // sync_only (draws that write guest memory, memexport) translates in place.
  enum class XdrTranslationState { kReady, kPending, kFailed };
  XdrTranslationState EnsureShadersTranslatedAsync(
      VulkanShader::VulkanTranslation* vertex_shader,
      VulkanShader::VulkanTranslation* pixel_shader, bool sync_only);

 private:
  enum class PipelineGeometryShader : uint32_t {
    kNone,
    kPointList,
    kRectangleList,
    kQuadList,
  };

  enum class PipelinePrimitiveTopology : uint32_t {
    kPointList,
    kLineList,
    kLineStrip,
    kTriangleList,
    kTriangleStrip,
    kTriangleFan,
    kLineListWithAdjacency,
    kPatchList,
  };

  enum class PipelinePolygonMode : uint32_t {
    kFill,
    kLine,
    kPoint,
  };

  enum class PipelineBlendFactor : uint32_t {
    kZero,
    kOne,
    kSrcColor,
    kOneMinusSrcColor,
    kDstColor,
    kOneMinusDstColor,
    kSrcAlpha,
    kOneMinusSrcAlpha,
    kDstAlpha,
    kOneMinusDstAlpha,
    kConstantColor,
    kOneMinusConstantColor,
    kConstantAlpha,
    kOneMinusConstantAlpha,
    kSrcAlphaSaturate,
  };

  // Update PipelineDescription::kVersion if anything is changed!
  XEPACKEDSTRUCT(PipelineRenderTarget, {
    PipelineBlendFactor src_color_blend_factor : 4;  // 4
    PipelineBlendFactor dst_color_blend_factor : 4;  // 8
    xenos::BlendOp color_blend_op : 3;               // 11
    PipelineBlendFactor src_alpha_blend_factor : 4;  // 15
    PipelineBlendFactor dst_alpha_blend_factor : 4;  // 19
    xenos::BlendOp alpha_blend_op : 3;               // 22
    uint32_t color_write_mask : 4;                   // 26
  });

  XEPACKEDSTRUCT(PipelineDescription, {
    uint64_t vertex_shader_hash;
    uint64_t vertex_shader_modification;
    // 0 if no pixel shader.
    uint64_t pixel_shader_hash;
    uint64_t pixel_shader_modification;
    VulkanRenderTargetCache::RenderPassKey render_pass_key;

    // Shader stages.
    PipelineGeometryShader geometry_shader : 2;  // 2
    // Input assembly.
    PipelinePrimitiveTopology primitive_topology : 3;  // 5
    uint32_t primitive_restart : 1;                    // 6
    // Rasterization.
    uint32_t depth_clamp_enable : 1;       // 7
    PipelinePolygonMode polygon_mode : 2;  // 9
    uint32_t cull_front : 1;               // 10
    uint32_t cull_back : 1;                // 11
    uint32_t front_face_clockwise : 1;     // 12
    // Depth / stencil.
    uint32_t depth_write_enable : 1;                      // 13
    xenos::CompareFunction depth_compare_op : 3;          // 15
    uint32_t stencil_test_enable : 1;                     // 17
    xenos::StencilOp stencil_front_fail_op : 3;           // 20
    xenos::StencilOp stencil_front_pass_op : 3;           // 23
    xenos::StencilOp stencil_front_depth_fail_op : 3;     // 26
    xenos::CompareFunction stencil_front_compare_op : 3;  // 29
    xenos::StencilOp stencil_back_fail_op : 3;            // 32

    xenos::StencilOp stencil_back_pass_op : 3;           // 3
    xenos::StencilOp stencil_back_depth_fail_op : 3;     // 6
    xenos::CompareFunction stencil_back_compare_op : 3;  // 9

    // Filled only for the attachments present in the render pass object.
    PipelineRenderTarget render_targets[xenos::kMaxColorRenderTargets];

    // Including all the padding, for a stable hash.
    PipelineDescription() { Reset(); }
    PipelineDescription(const PipelineDescription& description) {
      std::memcpy(this, &description, sizeof(*this));
    }
    PipelineDescription& operator=(const PipelineDescription& description) {
      std::memcpy(this, &description, sizeof(*this));
      return *this;
    }
    bool operator==(const PipelineDescription& description) const {
      return std::memcmp(this, &description, sizeof(*this)) == 0;
    }
    void Reset() { std::memset(this, 0, sizeof(*this)); }
    uint64_t GetHash() const { return XXH3_64bits(this, sizeof(*this)); }
    struct Hasher {
      size_t operator()(const PipelineDescription& description) const {
        return size_t(description.GetHash());
      }
    };
  });

  // XeniaDestiny: shader / pipeline storage records.
  // Same layout and version as the Direct3D 12 backend's guest shader storage,
  // so the .xsh file is shareable between the backends.
  XEPACKEDSTRUCT(ShaderStoredHeader, {
    uint64_t ucode_data_hash;

    uint32_t ucode_dword_count : 31;
    xenos::ShaderType type : 1;

    static constexpr uint32_t kVersion = 0x20201219;
  });
  XEPACKEDSTRUCT(PipelineStoredDescription, {
    uint64_t description_hash;
    PipelineDescription description;
  });
  // Bump when PipelineDescription, its enums or RenderPassKey change.
  static constexpr uint32_t kPipelineStorageVersion = 0x20261010;

  struct Pipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
    // The layouts are owned by the VulkanCommandProcessor, and must not be
    // destroyed by it while the pipeline cache is active.
    const PipelineLayoutProvider* pipeline_layout;
    // XeniaDestiny (SC-B): created ahead from a hint / first bound by a draw
    // (processor thread only; creation threads write only `pipeline`).
    bool xdr_ahead = false;
    bool xdr_used = false;
    Pipeline(const PipelineLayoutProvider* pipeline_layout_provider)
        : pipeline_layout(pipeline_layout_provider) {}
  };

  // Description that can be passed from the command processor thread to the
  // creation threads, with everything needed from caches pre-looked-up.
  struct PipelineCreationArguments {
    std::pair<const PipelineDescription, Pipeline>* pipeline;
    const VulkanShader::VulkanTranslation* vertex_shader;
    const VulkanShader::VulkanTranslation* pixel_shader;
    VkShaderModule geometry_shader;
    VkRenderPass render_pass;
  };

  union GeometryShaderKey {
    uint32_t key;
    struct {
      PipelineGeometryShader type : 2;
      uint32_t interpolator_count : 5;
      uint32_t user_clip_plane_count : 3;
      uint32_t user_clip_plane_cull : 1;
      uint32_t has_vertex_kill_and : 1;
      uint32_t has_point_size : 1;
      uint32_t has_point_coordinates : 1;
    };

    GeometryShaderKey() : key(0) { static_assert_size(*this, sizeof(key)); }

    struct Hasher {
      size_t operator()(const GeometryShaderKey& key) const {
        return std::hash<uint32_t>{}(key.key);
      }
    };
    bool operator==(const GeometryShaderKey& other_key) const {
      return key == other_key.key;
    }
    bool operator!=(const GeometryShaderKey& other_key) const {
      return !(*this == other_key);
    }
  };

  // Can be called from multiple threads.
  bool TranslateAnalyzedShader(SpirvShaderTranslator& translator,
                               VulkanShader::VulkanTranslation& translation);

  void WritePipelineRenderTargetDescription(
      reg::RB_BLENDCONTROL blend_control, uint32_t write_mask,
      PipelineRenderTarget& render_target_out) const;
  bool GetCurrentStateDescription(
      const VulkanShader::VulkanTranslation* vertex_shader,
      const VulkanShader::VulkanTranslation* pixel_shader,
      const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
      reg::RB_DEPTHCONTROL normalized_depth_control,
      uint32_t normalized_color_mask,
      VulkanRenderTargetCache::RenderPassKey render_pass_key,
      PipelineDescription& description_out) const;

  // Whether the pipeline for the given description is supported by the device.
  bool ArePipelineRequirementsMet(const PipelineDescription& description) const;

  static bool GetGeometryShaderKey(
      PipelineGeometryShader geometry_shader_type,
      SpirvShaderTranslator::Modification vertex_shader_modification,
      SpirvShaderTranslator::Modification pixel_shader_modification,
      GeometryShaderKey& key_out,
      bool vertex_kill_cull_distance = false);  // XeniaDestiny
  VkShaderModule GetGeometryShader(GeometryShaderKey key);

  // XeniaDestiny: the objects a pipeline is created with, shared by
  // ConfigurePipeline and the storage loader (command processor thread only).
  // Returns false if any of them can't be obtained. Leaves `pipeline` null.
  bool PrepareCreationArguments(
      const PipelineDescription& description,
      const VulkanShader::VulkanTranslation* vertex_shader,
      const VulkanShader::VulkanTranslation* pixel_shader,
      PipelineCreationArguments& creation_arguments_out);
  const PipelineLayoutProvider* GetPipelineLayoutForShaders(
      const VulkanShader::VulkanTranslation* vertex_shader,
      const VulkanShader::VulkanTranslation* pixel_shader) const;
  // XeniaDestiny: queue a newly translated shader / created pipeline for the
  // storage files (no-op without storage).
  void StoreShaderIfNeeded(Shader& shader);
  void StorePipeline(const PipelineDescription& description);
  void StorageWriteThread();

  // Can be called from creation threads - all needed data must be fully set up
  // at the point of the call: shaders must be translated, pipeline layout and
  // render pass objects must be available.
  bool EnsurePipelineCreated(
      const PipelineCreationArguments& creation_arguments);

  // XeniaDestiny: pipelines first needed by a draw are created on these
  // threads (--vulkan_pipeline_creation_threads) while the command processor
  // keeps recording, and EndSubmission waits for them - instead of one
  // vkCreateGraphicsPipelines after another on the command processor thread,
  // which stalled the first frame of new content for seconds (FINDINGS X598:
  // 345 pipelines, ~20 s, and the game's main-loop watchdog halted it).
  // Modeled on the Direct3D 12 PipelineCache's creation threads.
  void CreationThread(size_t thread_index);
  // XeniaDestiny: 0 = until the queue is empty, else stop at that host tick.
  void CreateQueuedPipelinesOnProcessorThread(uint64_t deadline_ticks = 0);

  VulkanCommandProcessor& command_processor_;
  const RegisterFile& register_file_;
  VulkanRenderTargetCache& render_target_cache_;
  VkShaderStageFlags guest_shader_vertex_stages_;

  // Temporary storage for AnalyzeUcode calls on the processor thread.
  StringBuffer ucode_disasm_buffer_;
  // Reusable shader translator on the command processor thread.
  std::unique_ptr<SpirvShaderTranslator> shader_translator_;

  struct LayoutUID {
    size_t uid;
    size_t vector_span_offset;
    size_t vector_span_length;
  };
  std::mutex layouts_mutex_;
  // Texture binding layouts of different shaders, for obtaining layout UIDs.
  std::vector<VulkanShader::TextureBinding> texture_binding_layouts_;
  // Map of texture binding layouts used by shaders, for obtaining UIDs. Keys
  // are XXH3 hashes of layouts, values need manual collision resolution using
  // layout_vector_offset:layout_length of texture_binding_layouts_.
  std::unordered_multimap<uint64_t, LayoutUID,
                          xe::hash::IdentityHasher<uint64_t>>
      texture_binding_layout_map_;

  // Ucode hash -> shader.
  std::unordered_map<uint64_t, VulkanShader*,
                     xe::hash::IdentityHasher<uint64_t>>
      shaders_;

  // Geometry shaders for Xenos primitive types not supported by Vulkan.
  // Stores VK_NULL_HANDLE if failed to create.
  std::unordered_map<GeometryShaderKey, VkShaderModule,
                     GeometryShaderKey::Hasher>
      geometry_shaders_;

  // Empty depth-only pixel shader for writing to depth buffer using fragment
  // shader interlock when no Xenos pixel shader provided.
  VkShaderModule depth_only_fragment_shader_ = VK_NULL_HANDLE;

  std::unordered_map<PipelineDescription, Pipeline, PipelineDescription::Hasher>
      pipelines_;

  // Previously used pipeline, to avoid lookups if the state wasn't changed.
  const std::pair<const PipelineDescription, Pipeline>* last_pipeline_ =
      nullptr;

  // XeniaDestiny: persistent shader / pipeline storage.
  std::filesystem::path shader_storage_cache_root_;
  uint32_t shader_storage_title_id_ = 0;
  // Incremented for each storage opened, stored in Shader::ucode_storage_index
  // when the shader is in the current storage file.
  uint32_t shader_storage_index_ = 0;
  FILE* shader_storage_file_ = nullptr;
  bool shader_storage_file_flush_needed_ = false;
  FILE* pipeline_storage_file_ = nullptr;
  bool pipeline_storage_file_flush_needed_ = false;
  std::mutex storage_write_request_lock_;
  std::condition_variable storage_write_request_cond_;
  // Protected with storage_write_request_lock_, notify_one
  // storage_write_request_cond_ when set.
  std::deque<const Shader*> storage_write_shader_queue_;
  std::deque<PipelineStoredDescription> storage_write_pipeline_queue_;
  bool storage_write_flush_shaders_ = false;
  bool storage_write_flush_pipelines_ = false;
  bool storage_write_thread_shutdown_ = false;
  std::unique_ptr<xe::threading::Thread> storage_write_thread_;

  // XeniaDestiny: pipeline creation threads (see CreationThread).
  std::mutex creation_request_lock_;
  std::condition_variable creation_request_cond_;
  // Protected with creation_request_lock_, notify_one creation_request_cond_
  // when set.
  std::deque<PipelineCreationArguments> creation_queue_;
  // XeniaDestiny (vulkan_async_shaders): translations queued for the creation
  // threads (taken before pipelines) and the ones not finished yet; both under
  // creation_request_lock_. The budget is the command processor thread's own.
  std::deque<VulkanShader::VulkanTranslation*> translation_queue_;
  std::unordered_set<const VulkanShader::VulkanTranslation*> translation_pending_;
  uint64_t translation_budget_used_ticks_ = 0;
  uint64_t xdr_translations_async_ = 0;
  uint64_t xdr_draws_deferred_ = 0;
  bool TranslateOnProcessorThread(VulkanShader::VulkanTranslation* t);

  // XeniaDestiny (SC-B, PLAN_SHADERS): pipeline hints. --vulkan_pipeline_hints
  // names an .xpso-format file; its descriptions are indexed by shader hash and,
  // when a shader is first loaded, every hinted pipeline whose other shader is
  // loaded too is translated and created ahead on the creation threads (their
  // own queues, taken only when no draw-requested work is waiting).
  struct XdrHintJob {
    uint32_t index;
    VulkanShader::VulkanTranslation* vertex_shader;
    VulkanShader::VulkanTranslation* pixel_shader;
  };
  void XdrLoadHints(bool edram_fragment_shader_interlock);
  void XdrOnShaderLoaded(const VulkanShader& shader);
  void XdrPumpHints();
  void XdrDrainIntake();
  void XdrLogCounters(bool final_line);
  // First time a draw binds a pipeline: stores a hinted one (and its shaders)
  // in the player's store, logs --xdr_pipeline_use_log.
  void XdrOnFirstUse(std::pair<const PipelineDescription, Pipeline>& pipeline);
  size_t xdr_hint_running_ = 0;   // ahead tasks being worked on (creation_request_lock_)
  size_t xdr_hint_cap_ = 1;       // at most this many ahead tasks at once
  FILE* xdr_use_log_ = nullptr;
  uint32_t xdr_use_log_lines_ = 0;
  bool xdr_use_log_tried_ = false;
  // Moves a hinted translation / pipeline a draw needs to the front of the
  // draw-requested queues (creation_request_lock_ must be held).
  bool XdrPromoteTranslationLocked(const VulkanShader::VulkanTranslation* t);
  bool XdrPromotePipelineLocked(
      const std::pair<const PipelineDescription, Pipeline>* pipeline);
  void XdrCountDrawTranslation() { ++xdr_draw_translations_; }
  bool xdr_hints_active_ = false;
  bool xdr_expand_hints_ = false;  // set once the storage is loaded
  std::vector<PipelineDescription> xdr_hint_descriptions_;
  std::unordered_map<uint64_t, std::vector<uint32_t>> xdr_hint_by_shader_;
  std::vector<uint8_t> xdr_hint_queued_;
  // Hook-captured microcode (guest-endian bytes) by hash, FIFO-capped; only loaded when a hint names the shader.
  struct XdrCaptured {
    xenos::ShaderType type;
    std::vector<uint8_t> ucode;
  };
  std::unordered_map<uint64_t, XdrCaptured> xdr_captured_;
  std::deque<uint64_t> xdr_captured_order_;
  size_t xdr_captured_bytes_ = 0;
  // Ahead work is ordered by the record index in the hint file (lowest first: the
  // order areas draw them in a ranked file).
  std::set<uint32_t> xdr_hint_candidates_;
  std::map<uint32_t, XdrHintJob> xdr_hint_jobs_;
  // Under creation_request_lock_.
  std::multimap<uint32_t, VulkanShader::VulkanTranslation*> xdr_hint_translation_queue_;
  std::multimap<uint32_t, PipelineCreationArguments> xdr_hint_creation_queue_;
  // Hinted pipelines a thread is creating right now (under creation_request_lock_).
  std::unordered_set<const void*> xdr_hint_inflight_;
  bool xdr_wait_hint_inflight_ = false;  // processor thread: a draw needs one of them
  std::atomic<uint64_t> xdr_hint_pipelines_ahead_{0};
  std::atomic<uint64_t> xdr_hint_translations_ahead_{0};
  uint64_t xdr_draw_translations_ = 0;
  uint64_t xdr_draw_pipelines_ = 0;
  uint64_t xdr_draw_logged_translations_ = 0, xdr_draw_logged_pipelines_ = 0;
  uint64_t xdr_ahead_logged_pipelines_ = 0, xdr_ahead_logged_translations_ = 0;
  uint64_t xdr_last_draw_log_ms_ = 0, xdr_last_ahead_log_ms_ = 0;
  // Number of threads that are currently creating a pipeline - incremented
  // when a pipeline is dequeued (the completion event can't be triggered before
  // this is zero). Protected with creation_request_lock_.
  size_t creation_threads_busy_ = 0;
  // Manual-reset event set when the last queued pipeline is created and there
  // are no more pipelines to create. This is triggered by the thread creating
  // the last pipeline.
  std::unique_ptr<xe::threading::Event> creation_completion_event_;
  // Whether setting the event on completion is queued. Protected with
  // creation_request_lock_, notify_one creation_request_cond_ when set.
  bool creation_completion_set_event_ = false;
  // Creation threads with this index or above need to be stopped as soon as
  // possible. Protected with creation_request_lock_, notify_all
  // creation_request_cond_ when set.
  size_t creation_threads_shutdown_from_ = SIZE_MAX;
  std::vector<std::unique_ptr<xe::threading::Thread>> creation_threads_;
  // Pipelines queued since the last EndSubmission (command processor thread),
  // for the "XDR: pipelines" log line.
  uint32_t creation_queued_in_submission_ = 0;
};

}  // namespace vulkan
}  // namespace gpu
}  // namespace xe

#endif  // XENIA_GPU_VULKAN_VULKAN_PIPELINE_STATE_CACHE_H_
