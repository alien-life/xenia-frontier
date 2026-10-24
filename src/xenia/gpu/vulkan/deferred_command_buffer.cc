/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/gpu/vulkan/deferred_command_buffer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#if XE_ARCH_AMD64
#include <immintrin.h>  // XeniaDestiny (DP-2): _mm_pause
#endif

#include "xenia/base/assert.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/clock.h"  // XeniaDestiny (DP-2)
#include "xenia/base/profiling.h"
#include "xenia/base/threading.h"  // XeniaDestiny (DP-2)
#include "xenia/gpu/gpu_flags.h"
#include "xenia/gpu/vulkan/vulkan_command_processor.h"

namespace xe {
namespace gpu {
namespace vulkan {

DeferredCommandBuffer::DeferredCommandBuffer(
    const VulkanCommandProcessor& command_processor, size_t initial_size)
    : command_processor_(command_processor) {
  command_stream_.reserve(initial_size / sizeof(uintmax_t));
}

DeferredCommandBuffer::~DeferredCommandBuffer() {
  // XeniaDestiny (DP-2)
  XdrStopThread();
  XdrBlock* block = xdr_first_block_;
  while (block) {
    XdrBlock* next = block->next;
    delete[] block->data;
    delete block;
    block = next;
  }
}

void DeferredCommandBuffer::Reset() { Reset(false); }

void DeferredCommandBuffer::Reset(bool xdr_chunked) {
  assert_false(xdr_streaming_);
  command_stream_.clear();
  // XeniaDestiny (DP-2)
  xdr_chunked_ = xdr_chunked;
  if (xdr_chunked) {
    if (!xdr_first_block_) {
      xdr_first_block_ = XdrNewBlock(kXdrBlockElements);
    }
    xdr_write_block_ = xdr_first_block_;
    xdr_write_position_ = 0;
    xdr_written_ = 0;
    xdr_last_wake_ = 0;
  }
}

void DeferredCommandBuffer::Execute(VkCommandBuffer command_buffer) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  // XeniaDestiny: set while the bound graphics pipeline's creation failed
  // (kXdrBindPipelineHandle) - its draws are skipped, as a draw is when
  // VulkanPipelineCache::ConfigurePipeline fails.
  const ui::vulkan::VulkanDevice::Functions& dfn =
      command_processor_.GetVulkanDevice()->functions();
  bool xdr_skip_graphics_draws = false;
  uint32_t xdr_draws_skipped = 0;
  if (xdr_chunked_) {
    // XeniaDestiny (DP-2): block storage replayed on this thread (the stream
    // could not be handed to the replay thread, or its submission failed).
    assert_false(xdr_streaming_);
    XdrReader reader = {xdr_first_block_, 0, 0};
    XdrReplay(command_buffer, reader, xdr_written_, false,
              xdr_skip_graphics_draws, xdr_draws_skipped);
  } else {
    const uintmax_t* stream = command_stream_.data();
    size_t stream_remaining = command_stream_.size();
    while (stream_remaining) {
      const CommandHeader& header =
          *reinterpret_cast<const CommandHeader*>(stream);
      stream += kCommandHeaderSizeElements;
      stream_remaining -= kCommandHeaderSizeElements;
      ExecuteCommand(dfn, header, stream, command_buffer,
                     xdr_skip_graphics_draws, xdr_draws_skipped);
      stream += header.arguments_size_elements;
      stream_remaining -= header.arguments_size_elements;
    }
  }
  if (xdr_draws_skipped) {
    XELOGW("XDR: pipelines: {} draws skipped - their pipeline is not created (failed, or not ready yet)",
           xdr_draws_skipped);
  }
}

// XeniaDestiny (DP-2): one command of Execute's loop (unchanged).
void DeferredCommandBuffer::ExecuteCommand(
    const ui::vulkan::VulkanDevice::Functions& dfn, const CommandHeader& header,
    const uintmax_t* stream, VkCommandBuffer command_buffer,
    bool& xdr_skip_graphics_draws, uint32_t& xdr_draws_skipped) {
  {
    switch (header.command) {
      case Command::kVkBeginRenderPass: {
        auto& args = *reinterpret_cast<const ArgsVkBeginRenderPass*>(stream);
        size_t offset_bytes = sizeof(ArgsVkBeginRenderPass);
        VkRenderPassBeginInfo render_pass_begin_info;
        render_pass_begin_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        render_pass_begin_info.pNext = nullptr;
        render_pass_begin_info.renderPass = args.render_pass;
        render_pass_begin_info.framebuffer = args.framebuffer;
        render_pass_begin_info.renderArea = args.render_area;
        render_pass_begin_info.clearValueCount = args.clear_value_count;
        if (render_pass_begin_info.clearValueCount) {
          offset_bytes = xe::align(offset_bytes, alignof(VkClearValue));
          render_pass_begin_info.pClearValues =
              reinterpret_cast<const VkClearValue*>(
                  reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
          offset_bytes +=
              sizeof(VkClearValue) * render_pass_begin_info.clearValueCount;
        } else {
          render_pass_begin_info.pClearValues = nullptr;
        }
        dfn.vkCmdBeginRenderPass(command_buffer, &render_pass_begin_info,
                                 args.contents);
      } break;

      case Command::kVkBindDescriptorSets: {
        auto& args = *reinterpret_cast<const ArgsVkBindDescriptorSets*>(stream);
        size_t offset_bytes = xe::align(sizeof(ArgsVkBindDescriptorSets),
                                        alignof(VkDescriptorSet));
        const VkDescriptorSet* descriptor_sets =
            reinterpret_cast<const VkDescriptorSet*>(
                reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        offset_bytes += sizeof(VkDescriptorSet) * args.descriptor_set_count;
        const uint32_t* dynamic_offsets = nullptr;
        if (args.dynamic_offset_count) {
          offset_bytes = xe::align(offset_bytes, alignof(uint32_t));
          dynamic_offsets = reinterpret_cast<const uint32_t*>(
              reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
          offset_bytes += sizeof(uint32_t) * args.dynamic_offset_count;
        }
        dfn.vkCmdBindDescriptorSets(command_buffer, args.pipeline_bind_point,
                                    args.layout, args.first_set,
                                    args.descriptor_set_count, descriptor_sets,
                                    args.dynamic_offset_count, dynamic_offsets);
      } break;

      case Command::kVkBindIndexBuffer: {
        auto& args = *reinterpret_cast<const ArgsVkBindIndexBuffer*>(stream);
        dfn.vkCmdBindIndexBuffer(command_buffer, args.buffer, args.offset,
                                 args.index_type);
      } break;

      // XeniaDestiny
      case Command::kVkBeginQuery: {
        auto& args = *reinterpret_cast<const ArgsVkQuery*>(stream);
        dfn.vkCmdBeginQuery(command_buffer, args.query_pool, args.query,
                            args.flags);
      } break;

      case Command::kVkEndQuery: {
        auto& args = *reinterpret_cast<const ArgsVkQuery*>(stream);
        dfn.vkCmdEndQuery(command_buffer, args.query_pool, args.query);
      } break;

      case Command::kVkBindPipeline: {
        auto& args = *reinterpret_cast<const ArgsVkBindPipeline*>(stream);
        dfn.vkCmdBindPipeline(command_buffer, args.pipeline_bind_point,
                              args.pipeline);
        if (args.pipeline_bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
          xdr_skip_graphics_draws = false;  // XeniaDestiny
        }
      } break;

      // XeniaDestiny: the pipeline cache's creation threads have finished by
      // now (VulkanPipelineCache::EndSubmission), or, with
      // vulkan_pipeline_wait_ms >= 0, may still be creating it (then the draws
      // are skipped this time).
      case Command::kXdrBindPipelineHandle: {
        auto& args =
            *reinterpret_cast<const ArgsXdrBindPipelineHandle*>(stream);
        VkPipeline pipeline = XdrLoadPipeline(args.pipeline_handle);
        bool skip = pipeline == VK_NULL_HANDLE;
        if (!skip) {
          dfn.vkCmdBindPipeline(command_buffer, args.pipeline_bind_point,
                                pipeline);
        }
        if (args.pipeline_bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
          xdr_skip_graphics_draws = skip;
        }
      } break;

      case Command::kVkBindVertexBuffers: {
        auto& args = *reinterpret_cast<const ArgsVkBindVertexBuffers*>(stream);
        size_t offset_bytes =
            xe::align(sizeof(ArgsVkBindVertexBuffers), alignof(VkBuffer));
        const VkBuffer* buffers = reinterpret_cast<const VkBuffer*>(
            reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        offset_bytes =
            xe::align(offset_bytes + sizeof(VkBuffer) * args.binding_count,
                      alignof(VkDeviceSize));
        const VkDeviceSize* offsets = reinterpret_cast<const VkDeviceSize*>(
            reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        dfn.vkCmdBindVertexBuffers(command_buffer, args.first_binding,
                                   args.binding_count, buffers, offsets);
      } break;

      case Command::kVkClearAttachments: {
        auto& args = *reinterpret_cast<const ArgsVkClearAttachments*>(stream);
        size_t offset_bytes = xe::align(sizeof(ArgsVkClearAttachments),
                                        alignof(VkClearAttachment));
        const VkClearAttachment* attachments =
            reinterpret_cast<const VkClearAttachment*>(
                reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        offset_bytes = xe::align(
            offset_bytes + sizeof(VkClearAttachment) * args.attachment_count,
            alignof(VkClearRect));
        const VkClearRect* rects = reinterpret_cast<const VkClearRect*>(
            reinterpret_cast<const uint8_t*>(stream) + offset_bytes);
        dfn.vkCmdClearAttachments(command_buffer, args.attachment_count,
                                  attachments, args.rect_count, rects);
      } break;

      case Command::kVkClearColorImage: {
        auto& args = *reinterpret_cast<const ArgsVkClearColorImage*>(stream);
        dfn.vkCmdClearColorImage(
            command_buffer, args.image, args.image_layout, &args.color,
            args.range_count,
            reinterpret_cast<const VkImageSubresourceRange*>(
                reinterpret_cast<const uint8_t*>(stream) +
                xe::align(sizeof(ArgsVkClearColorImage),
                          alignof(VkImageSubresourceRange))));
      } break;

      case Command::kVkCopyBuffer: {
        auto& args = *reinterpret_cast<const ArgsVkCopyBuffer*>(stream);
        dfn.vkCmdCopyBuffer(
            command_buffer, args.src_buffer, args.dst_buffer, args.region_count,
            reinterpret_cast<const VkBufferCopy*>(
                reinterpret_cast<const uint8_t*>(stream) +
                xe::align(sizeof(ArgsVkCopyBuffer), alignof(VkBufferCopy))));
      } break;

      case Command::kVkCopyBufferToImage: {
        auto& args = *reinterpret_cast<const ArgsVkCopyBufferToImage*>(stream);
        dfn.vkCmdCopyBufferToImage(
            command_buffer, args.src_buffer, args.dst_image,
            args.dst_image_layout, args.region_count,
            reinterpret_cast<const VkBufferImageCopy*>(
                reinterpret_cast<const uint8_t*>(stream) +
                xe::align(sizeof(ArgsVkCopyBufferToImage),
                          alignof(VkBufferImageCopy))));
      } break;

      case Command::kVkBlitImage: {
        auto& args = *reinterpret_cast<const ArgsVkBlitImage*>(stream);
        dfn.vkCmdBlitImage(
            command_buffer, args.src_image, args.src_image_layout,
            args.dst_image, args.dst_image_layout, args.region_count,
            reinterpret_cast<const VkImageBlit*>(
                reinterpret_cast<const uint8_t*>(stream) +
                xe::align(sizeof(ArgsVkBlitImage), alignof(VkImageBlit))),
            args.filter);
      } break;

      case Command::kVkDispatch: {
        auto& args = *reinterpret_cast<const ArgsVkDispatch*>(stream);
        dfn.vkCmdDispatch(command_buffer, args.group_count_x,
                          args.group_count_y, args.group_count_z);
      } break;

      case Command::kVkDraw: {
        if (xdr_skip_graphics_draws) {
          ++xdr_draws_skipped;
          break;
        }
        auto& args = *reinterpret_cast<const ArgsVkDraw*>(stream);
        dfn.vkCmdDraw(command_buffer, args.vertex_count, args.instance_count,
                      args.first_vertex, args.first_instance);
      } break;

      case Command::kVkDrawIndexed: {
        if (xdr_skip_graphics_draws) {
          ++xdr_draws_skipped;
          break;
        }
        auto& args = *reinterpret_cast<const ArgsVkDrawIndexed*>(stream);
        dfn.vkCmdDrawIndexed(command_buffer, args.index_count,
                             args.instance_count, args.first_index,
                             args.vertex_offset, args.first_instance);
      } break;

      case Command::kVkEndRenderPass:
        dfn.vkCmdEndRenderPass(command_buffer);
        break;

      case Command::kVkPipelineBarrier: {
        auto& args = *reinterpret_cast<const ArgsVkPipelineBarrier*>(stream);
        size_t barrier_offset_bytes = sizeof(ArgsVkPipelineBarrier);
        const VkMemoryBarrier* memory_barriers = nullptr;
        if (args.memory_barrier_count) {
          barrier_offset_bytes =
              xe::align(barrier_offset_bytes, alignof(VkMemoryBarrier));
          memory_barriers = reinterpret_cast<const VkMemoryBarrier*>(
              reinterpret_cast<const uint8_t*>(stream) + barrier_offset_bytes);
          barrier_offset_bytes +=
              sizeof(VkMemoryBarrier) * args.memory_barrier_count;
        }
        const VkBufferMemoryBarrier* buffer_memory_barriers = nullptr;
        if (args.buffer_memory_barrier_count) {
          barrier_offset_bytes =
              xe::align(barrier_offset_bytes, alignof(VkBufferMemoryBarrier));
          buffer_memory_barriers =
              reinterpret_cast<const VkBufferMemoryBarrier*>(
                  reinterpret_cast<const uint8_t*>(stream) +
                  barrier_offset_bytes);
          barrier_offset_bytes +=
              sizeof(VkBufferMemoryBarrier) * args.buffer_memory_barrier_count;
        }
        const VkImageMemoryBarrier* image_memory_barriers = nullptr;
        if (args.image_memory_barrier_count) {
          barrier_offset_bytes =
              xe::align(barrier_offset_bytes, alignof(VkImageMemoryBarrier));
          image_memory_barriers = reinterpret_cast<const VkImageMemoryBarrier*>(
              reinterpret_cast<const uint8_t*>(stream) + barrier_offset_bytes);
          barrier_offset_bytes +=
              sizeof(VkImageMemoryBarrier) * args.image_memory_barrier_count;
        }
        dfn.vkCmdPipelineBarrier(
            command_buffer, args.src_stage_mask, args.dst_stage_mask,
            args.dependency_flags, args.memory_barrier_count, memory_barriers,
            args.buffer_memory_barrier_count, buffer_memory_barriers,
            args.image_memory_barrier_count, image_memory_barriers);
      } break;

      case Command::kVkPushConstants: {
        auto& args = *reinterpret_cast<const ArgsVkPushConstants*>(stream);
        dfn.vkCmdPushConstants(command_buffer, args.layout, args.stage_flags,
                               args.offset, args.size,
                               reinterpret_cast<const uint8_t*>(stream) +
                                   sizeof(ArgsVkPushConstants));
      } break;

      case Command::kVkSetBlendConstants: {
        auto& args = *reinterpret_cast<const ArgsVkSetBlendConstants*>(stream);
        dfn.vkCmdSetBlendConstants(command_buffer, args.blend_constants);
      } break;

      case Command::kVkSetDepthBias: {
        auto& args = *reinterpret_cast<const ArgsVkSetDepthBias*>(stream);
        dfn.vkCmdSetDepthBias(command_buffer, args.depth_bias_constant_factor,
                              args.depth_bias_clamp,
                              args.depth_bias_slope_factor);
      } break;

      case Command::kVkSetScissor: {
        auto& args = *reinterpret_cast<const ArgsVkSetScissor*>(stream);
        dfn.vkCmdSetScissor(
            command_buffer, args.first_scissor, args.scissor_count,
            reinterpret_cast<const VkRect2D*>(
                reinterpret_cast<const uint8_t*>(stream) +
                xe::align(sizeof(ArgsVkSetScissor), alignof(VkRect2D))));
      } break;

      case Command::kVkSetStencilCompareMask: {
        auto& args =
            *reinterpret_cast<const ArgsSetStencilMaskReference*>(stream);
        dfn.vkCmdSetStencilCompareMask(command_buffer, args.face_mask,
                                       args.mask_reference);
      } break;

      case Command::kVkSetStencilReference: {
        auto& args =
            *reinterpret_cast<const ArgsSetStencilMaskReference*>(stream);
        dfn.vkCmdSetStencilReference(command_buffer, args.face_mask,
                                     args.mask_reference);
      } break;

      case Command::kVkSetStencilWriteMask: {
        auto& args =
            *reinterpret_cast<const ArgsSetStencilMaskReference*>(stream);
        dfn.vkCmdSetStencilWriteMask(command_buffer, args.face_mask,
                                     args.mask_reference);
      } break;

      case Command::kVkSetViewport: {
        auto& args = *reinterpret_cast<const ArgsVkSetViewport*>(stream);
        dfn.vkCmdSetViewport(
            command_buffer, args.first_viewport, args.viewport_count,
            reinterpret_cast<const VkViewport*>(
                reinterpret_cast<const uint8_t*>(stream) +
                xe::align(sizeof(ArgsVkSetViewport), alignof(VkViewport))));
      } break;

      default:
        assert_unhandled_case(header.command);
        break;
    }
  }
}

void DeferredCommandBuffer::CmdVkPipelineBarrier(
    VkPipelineStageFlags src_stage_mask, VkPipelineStageFlags dst_stage_mask,
    VkDependencyFlags dependency_flags, uint32_t memory_barrier_count,
    const VkMemoryBarrier* memory_barriers,
    uint32_t buffer_memory_barrier_count,
    const VkBufferMemoryBarrier* buffer_memory_barriers,
    uint32_t image_memory_barrier_count,
    const VkImageMemoryBarrier* image_memory_barriers) {
  size_t arguments_size = sizeof(ArgsVkPipelineBarrier);
  size_t memory_barriers_offset = 0;
  if (memory_barrier_count) {
    arguments_size = xe::align(arguments_size, alignof(VkMemoryBarrier));
    memory_barriers_offset = arguments_size;
    arguments_size += sizeof(VkMemoryBarrier) * memory_barrier_count;
  }
  size_t buffer_memory_barriers_offset = 0;
  if (buffer_memory_barrier_count) {
    arguments_size = xe::align(arguments_size, alignof(VkBufferMemoryBarrier));
    buffer_memory_barriers_offset = arguments_size;
    arguments_size +=
        sizeof(VkBufferMemoryBarrier) * buffer_memory_barrier_count;
  }
  size_t image_memory_barriers_offset = 0;
  if (image_memory_barrier_count) {
    arguments_size = xe::align(arguments_size, alignof(VkImageMemoryBarrier));
    image_memory_barriers_offset = arguments_size;
    arguments_size += sizeof(VkImageMemoryBarrier) * image_memory_barrier_count;
  }
  uint8_t* args_ptr = reinterpret_cast<uint8_t*>(
      WriteCommand(Command::kVkPipelineBarrier, arguments_size));
  auto& args = *reinterpret_cast<ArgsVkPipelineBarrier*>(args_ptr);
  args.src_stage_mask = src_stage_mask;
  args.dst_stage_mask = dst_stage_mask;
  args.dependency_flags = dependency_flags;
  args.memory_barrier_count = memory_barrier_count;
  args.buffer_memory_barrier_count = buffer_memory_barrier_count;
  args.image_memory_barrier_count = image_memory_barrier_count;
  if (memory_barrier_count) {
    std::memcpy(args_ptr + memory_barriers_offset, memory_barriers,
                sizeof(VkMemoryBarrier) * memory_barrier_count);
  }
  if (buffer_memory_barrier_count) {
    std::memcpy(args_ptr + buffer_memory_barriers_offset,
                buffer_memory_barriers,
                sizeof(VkBufferMemoryBarrier) * buffer_memory_barrier_count);
  }
  if (image_memory_barrier_count) {
    std::memcpy(args_ptr + image_memory_barriers_offset, image_memory_barriers,
                sizeof(VkImageMemoryBarrier) * image_memory_barrier_count);
  }
}

void* DeferredCommandBuffer::WriteCommand(Command command,
                                          size_t arguments_size_bytes) {
  size_t arguments_size_elements =
      (arguments_size_bytes + sizeof(uintmax_t) - 1) / sizeof(uintmax_t);
  if (xdr_chunked_) {
    return XdrWriteCommandChunked(command, arguments_size_elements);
  }
  size_t offset = command_stream_.size();
  command_stream_.resize(offset + kCommandHeaderSizeElements +
                         arguments_size_elements);
  CommandHeader& header =
      *reinterpret_cast<CommandHeader*>(command_stream_.data() + offset);
  header.command = command;
  header.arguments_size_elements = uint32_t(arguments_size_elements);
  return command_stream_.data() + (offset + kCommandHeaderSizeElements);
}

// XeniaDestiny (DP-2): block storage and the replay thread.

DeferredCommandBuffer::XdrBlock* DeferredCommandBuffer::XdrNewBlock(
    size_t capacity) {
  XdrBlock* block = new XdrBlock;
  block->data = new uintmax_t[capacity];
  block->capacity = capacity;
  block->next = nullptr;
  return block;
}

void* DeferredCommandBuffer::XdrWriteCommandChunked(
    Command command, size_t arguments_size_elements) {
  // A block always keeps room for the kXdrBlockEnd header.
  size_t size = kCommandHeaderSizeElements + arguments_size_elements;
  XdrBlock* block = xdr_write_block_;
  if (xdr_write_position_ + size + kCommandHeaderSizeElements >
      block->capacity) {
    CommandHeader& end_header = *reinterpret_cast<CommandHeader*>(
        block->data + xdr_write_position_);
    end_header.command = Command::kXdrBlockEnd;
    end_header.arguments_size_elements = 0;
    xdr_written_ += kCommandHeaderSizeElements;
    XdrBlock* next = block->next;
    if (!next || next->capacity < size + kCommandHeaderSizeElements) {
      // Linked in before the reader can reach block's end (not published).
      XdrBlock* inserted = XdrNewBlock(std::max(
          kXdrBlockElements, size + kCommandHeaderSizeElements));
      inserted->next = next;
      block->next = inserted;
      next = inserted;
    }
    block = next;
    xdr_write_block_ = block;
    xdr_write_position_ = 0;
  }
  CommandHeader& header =
      *reinterpret_cast<CommandHeader*>(block->data + xdr_write_position_);
  header.command = command;
  header.arguments_size_elements = uint32_t(arguments_size_elements);
  void* arguments =
      block->data + (xdr_write_position_ + kCommandHeaderSizeElements);
  xdr_write_position_ += size;
  xdr_written_ += size;
  return arguments;
}

bool DeferredCommandBuffer::XdrReplay(VkCommandBuffer command_buffer,
                                      XdrReader& reader, uint64_t end,
                                      bool stop_at_unready,
                                      bool& skip_graphics_draws,
                                      uint32_t& draws_skipped,
                                      XdrGrace* grace) {
  const ui::vulkan::VulkanDevice::Functions& dfn =
      command_processor_.GetVulkanDevice()->functions();
  while (reader.consumed < end) {
    const uintmax_t* position = reader.block->data + reader.position;
    const CommandHeader& header =
        *reinterpret_cast<const CommandHeader*>(position);
    if (header.command == Command::kXdrBlockEnd) {
      reader.block = reader.block->next;
      reader.position = 0;
      reader.consumed += kCommandHeaderSizeElements;
      continue;
    }
    const uintmax_t* arguments = position + kCommandHeaderSizeElements;
    if (header.command == Command::kXdrBindPipelineHandle) {
      const VkPipeline* handle =
          reinterpret_cast<const ArgsXdrBindPipelineHandle*>(arguments)
              ->pipeline_handle;
      if (XdrLoadPipeline(handle) == VK_NULL_HANDLE) {
        if (stop_at_unready) {
          return false;
        }
        if (grace) {
          uint64_t wait_start = xe::Clock::QueryHostTickCount();
          uint64_t deadline =
              grace->base + (wait_start - grace->start - grace->waited);
          uint64_t now = wait_start;
          while (now < deadline && XdrLoadPipeline(handle) == VK_NULL_HANDLE) {
            std::this_thread::yield();
            now = xe::Clock::QueryHostTickCount();
          }
          grace->waited += now - wait_start;
        }
      }
    }
    ExecuteCommand(dfn, header, arguments, command_buffer, skip_graphics_draws,
                   draws_skipped);
    size_t size = kCommandHeaderSizeElements + header.arguments_size_elements;
    reader.position += size;
    reader.consumed += size;
  }
  return true;
}

void DeferredCommandBuffer::XdrStreamBegin(VkCommandBuffer command_buffer) {
  assert_true(xdr_chunked_);
  assert_false(xdr_streaming_);
  if (!xdr_thread_.joinable()) {
    xdr_stop_ = false;
    xdr_thread_ = std::thread([this]() { XdrThreadMain(); });
  }
  xdr_committed_.store(xdr_written_, std::memory_order_relaxed);
  xdr_final_.store(false, std::memory_order_relaxed);
  xdr_abort_.store(false, std::memory_order_relaxed);
  xdr_job_command_buffer_ = command_buffer;
  xdr_job_reader_ = {xdr_first_block_, 0, 0};
  xdr_job_result_ = {};
  xdr_last_wake_ = xdr_written_;
  {
    std::lock_guard<std::mutex> lock(xdr_mutex_);
    xdr_job_ = true;
    xdr_done_ = false;
  }
  xdr_worker_cv_.notify_one();
  xdr_streaming_ = true;
}

void DeferredCommandBuffer::XdrWake() {
  xdr_last_wake_ = xdr_written_;
  // Pairs with the fence after the replay thread sets xdr_sleeping_: either
  // it sees the new xdr_committed_, or this sees it sleeping.
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (xdr_sleeping_.load(std::memory_order_relaxed)) {
    { std::lock_guard<std::mutex> lock(xdr_mutex_); }
    xdr_worker_cv_.notify_one();
  }
}

DeferredCommandBuffer::XdrStreamResult DeferredCommandBuffer::XdrStreamFinish(
    bool abort) {
  if (!xdr_streaming_) {
    return {};
  }
  xdr_committed_.store(xdr_written_, std::memory_order_release);
  if (abort) {
    xdr_abort_.store(true, std::memory_order_release);
  }
  xdr_final_ticks_ = xe::Clock::QueryHostTickCount();
  xdr_final_.store(true, std::memory_order_release);
  { std::lock_guard<std::mutex> lock(xdr_mutex_); }
  xdr_worker_cv_.notify_one();
  {
    std::unique_lock<std::mutex> lock(xdr_mutex_);
    xdr_done_cv_.wait(lock, [this]() { return xdr_done_; });
    xdr_done_ = false;
  }
  xdr_streaming_ = false;
  xdr_job_command_buffer_ = VK_NULL_HANDLE;
  if (!abort && xdr_job_result_.elements != xdr_written_) {
    static uint32_t mismatch_lines = 0;
    if (mismatch_lines < 20) {
      ++mismatch_lines;
      XELOGE("XDR: replay: {} of {} stream elements recorded",
             xdr_job_result_.elements, xdr_written_);
    }
  }
  if (xdr_job_result_.draws_skipped) {
    XELOGW("XDR: pipelines: {} draws skipped - their pipeline is not created (failed, or not ready yet)",
           xdr_job_result_.draws_skipped);
  }
  return xdr_job_result_;
}

void DeferredCommandBuffer::XdrThreadMain() {
  xe::threading::set_name("GPU Replay");
  for (;;) {
    {
      std::unique_lock<std::mutex> lock(xdr_mutex_);
      xdr_worker_cv_.wait(lock, [this]() { return xdr_job_ || xdr_stop_; });
      if (!xdr_job_) {
        return;
      }
    }
    VkCommandBuffer command_buffer = xdr_job_command_buffer_;
    XdrReader& reader = xdr_job_reader_;
    XdrStreamResult& result = xdr_job_result_;
    bool skip_graphics_draws = false;
    uint32_t draws_skipped = 0;
    for (;;) {
      if (xdr_abort_.load(std::memory_order_acquire)) {
        break;
      }
      // final before committed: committed is complete once final is seen.
      bool is_final = xdr_final_.load(std::memory_order_acquire);
      uint64_t end = xdr_committed_.load(std::memory_order_acquire);
      bool parked = false;
      if (reader.consumed < end) {
        uint64_t replay_start = xe::Clock::QueryHostTickCount();
        // xdr_final_ticks_ is read only once xdr_final_ is seen.
        XdrGrace grace = {
            is_final ? xdr_final_ticks_ + result.worker_ticks : 0,
            replay_start, 0};
        bool all = XdrReplay(command_buffer, reader, end, !is_final,
                             skip_graphics_draws, draws_skipped,
                             is_final ? &grace : nullptr);
        result.worker_ticks += xe::Clock::QueryHostTickCount() - replay_start;
        result.grace_ticks += grace.waited;
        if (all) {
          continue;
        }
        // A pipeline still being created: recheck on the next wake, decide at
        // the end of the submission.
        parked = true;
        result.parked = true;
      } else if (is_final) {
        break;
      }
      if (!parked) {
        // Caught up: spin briefly before sleeping (the next draw is usually
        // published within microseconds).
        bool more = false;
        for (uint32_t i = 0; i < 256; ++i) {
#if XE_ARCH_AMD64
          _mm_pause();
#endif
          if (xdr_committed_.load(std::memory_order_acquire) !=
                  reader.consumed ||
              xdr_final_.load(std::memory_order_acquire)) {
            more = true;
            break;
          }
        }
        if (more) {
          continue;
        }
      }
      uint64_t seen = xdr_committed_.load(std::memory_order_relaxed);
      xdr_sleeping_.store(true, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_seq_cst);
      {
        std::unique_lock<std::mutex> lock(xdr_mutex_);
        xdr_worker_cv_.wait(lock, [this, seen, parked, &reader]() {
          uint64_t committed = xdr_committed_.load(std::memory_order_acquire);
          return xdr_final_.load(std::memory_order_acquire) ||
                 (parked ? committed != seen : committed != reader.consumed);
        });
      }
      xdr_sleeping_.store(false, std::memory_order_relaxed);
    }
    result.elements = reader.consumed;
    result.draws_skipped = draws_skipped;
    {
      std::lock_guard<std::mutex> lock(xdr_mutex_);
      xdr_job_ = false;
      xdr_done_ = true;
    }
    xdr_done_cv_.notify_one();
  }
}

void DeferredCommandBuffer::XdrStopThread() {
  if (xdr_streaming_) {
    XdrStreamFinish(true);
  }
  if (!xdr_thread_.joinable()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(xdr_mutex_);
    xdr_stop_ = true;
  }
  xdr_worker_cv_.notify_one();
  xdr_thread_.join();
}

}  // namespace vulkan
}  // namespace gpu
}  // namespace xe
