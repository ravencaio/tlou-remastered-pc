#include <atomic>
#include <algorithm>
#include <unordered_map>
#include <chrono>
// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <boost/container/small_vector.hpp>
#include "common/alignment.h"
#include "gow3_toggles.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/liverpool_to_vk.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_low_vram.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_scene_resolution.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/blit_helper.h"
#include "video_core/texture_cache/image.h"

#include <vulkan/vulkan_format_traits.hpp>

namespace Vulkan {

static vk::ImageType ConvertImageType(AmdGpu::ImageType type) noexcept {
    switch (type) {
    case AmdGpu::ImageType::Color1D:
    case AmdGpu::ImageType::Color1DArray:
        return vk::ImageType::e1D;
    case AmdGpu::ImageType::Color2D:
    case AmdGpu::ImageType::Color2DMsaa:
    case AmdGpu::ImageType::Color2DArray:
        return vk::ImageType::e2D;
    case AmdGpu::ImageType::Color3D:
        return vk::ImageType::e3D;
    default:
        UNREACHABLE_MSG("Unexpected image type {}", u32(type));
    }
}

static std::pair<u32, u32> SanitizeCopyLayers(const VideoCore::ImageInfo& src_info,
                                              const VideoCore::ImageInfo& dst_info,
                                              const u32 depth) {
    const auto vk_src_type = ConvertImageType(src_info.type);
    const auto vk_dst_type = ConvertImageType(dst_info.type);

    u32 src_layers = src_info.resources.layers;
    u32 dst_layers = dst_info.resources.layers;

    // 3D images can only use 1 layer.
    if (vk_src_type == vk::ImageType::e3D && src_layers != 1) {
        LOG_WARNING(Render_Vulkan, "Coercing copy 3D source layers {} to 1.", src_layers);
        src_layers = 1;
    }
    if (vk_dst_type == vk::ImageType::e3D && dst_layers != 1) {
        LOG_WARNING(Render_Vulkan, "Coercing copy 3D destination layers {} to 1.", dst_layers);
        dst_layers = 1;
    }

    // If the image type is equal, layer count must match. Take the minimum of both.
    if (vk_src_type == vk_dst_type) {
        if (src_layers != dst_layers) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy source layers {} and destination layers {} to minimum.",
                        src_layers, dst_layers);
            src_layers = dst_layers = std::min(src_layers, dst_layers);
        }
    } else {
        // For 2D <-> 3D copies, 2D layer count must equal 3D depth.
        if (vk_src_type == vk::ImageType::e2D && vk_dst_type == vk::ImageType::e3D &&
            src_layers != depth) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy 2D source layers {} to 3D destination depth {}", src_layers,
                        depth);
            src_layers = depth;
        }
        if (vk_src_type == vk::ImageType::e3D && vk_dst_type == vk::ImageType::e2D &&
            dst_layers != depth) {
            LOG_WARNING(Render_Vulkan,
                        "Coercing copy 2D destination layers {} to 3D source depth {}", dst_layers,
                        depth);
            dst_layers = depth;
        }
    }

    return std::make_pair(src_layers, dst_layers);
}

static u32 BufferImageCopySize(const vk::BufferImageCopy& copy, const vk::Format pixel_format) {
    const u32 row_length = copy.bufferRowLength ? copy.bufferRowLength : copy.imageExtent.width;
    const u32 height = copy.bufferImageHeight ? copy.bufferImageHeight : copy.imageExtent.height;

    const auto block = vk::blockExtent(pixel_format);
    const u32 block_size = vk::blockSize(pixel_format);
    const u32 row_pitch = (row_length / block[0]) * block_size;
    const u32 slice_pitch = (height / block[1]) * row_pitch;

    const u32 width_in_blocks = (copy.imageExtent.width + block[0] - 1) / block[0];
    const u32 height_in_blocks = (copy.imageExtent.height + block[1] - 1) / block[1];
    const u32 num_slices = copy.imageExtent.depth * copy.imageSubresource.layerCount;

    return (num_slices - 1) * slice_pitch + (height_in_blocks - 1) * row_pitch +
           width_in_blocks * block_size;
}

// gow3 24 Oct 2026 diagnostics: buffer/image copy regions past the buffer's end or the image's
// level are logged (the first 16), as buffer copies are (CopyBuffer).
static void CheckImageCopies(const char* what, const VideoCore::Image& image,
                             const VideoCore::Buffer& buffer,
                             std::span<const vk::BufferImageCopy> copies) {
    static std::atomic<u32> logged{0};
    for (const auto& copy : copies) {
        const u32 level = copy.imageSubresource.mipLevel;
        const u32 width = std::max(image.info.size.width >> level, 1u);
        const u32 height = std::max(image.info.size.height >> level, 1u);
        const u32 depth = std::max(image.info.size.depth >> level, 1u);
        const u64 size = BufferImageCopySize(copy, image.info.pixel_format);
        const bool past_buffer = copy.bufferOffset + size > buffer.SizeBytes();
        const bool past_image =
            level >= image.info.resources.levels ||
            u32(copy.imageOffset.x) + copy.imageExtent.width > width ||
            u32(copy.imageOffset.y) + copy.imageExtent.height > height ||
            u32(copy.imageOffset.z) + copy.imageExtent.depth > depth ||
            copy.imageSubresource.baseArrayLayer + copy.imageSubresource.layerCount >
                image.info.resources.layers;
        if ((past_buffer || past_image) && logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            std::printf("Image %s past %s: image %#llx %ux%ux%u levels %u layers %u, level %u "
                        "offset %d,%d,%d extent %ux%ux%u layers %u+%u; buffer %#llx size %#llx, "
                        "offset %#llx + %#llx\n",
                        what, past_buffer ? "the buffer's end" : "the image",
                        (unsigned long long)image.info.guest_address, image.info.size.width,
                        image.info.size.height, image.info.size.depth, image.info.resources.levels,
                        image.info.resources.layers, level, copy.imageOffset.x, copy.imageOffset.y,
                        copy.imageOffset.z, copy.imageExtent.width, copy.imageExtent.height,
                        copy.imageExtent.depth, copy.imageSubresource.baseArrayLayer,
                        copy.imageSubresource.layerCount, (unsigned long long)buffer.CpuAddr(),
                        (unsigned long long)buffer.SizeBytes(), (unsigned long long)copy.bufferOffset,
                        (unsigned long long)size);
            std::fflush(stdout);
        }
    }
}

Runtime::Runtime(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_}, staging_pool{instance_, scheduler_} {
    blit_helper = std::make_unique<VideoCore::BlitHelper>(instance, scheduler);

    memory_barrier.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands;
    memory_barrier.dstAccessMask =
        vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
}

void Runtime::TickFrame() {
    staging_pool.TickFrame();
}

void Runtime::CopyBuffer(const VideoCore::Buffer* src, const VideoCore::Buffer* dst,
                         std::span<const vk::BufferCopy> copies) {
    if (scheduler.CurrentLane() == Lane::Compute && !src->is_guest_memory && !upload_in_order) {
        // An upload for a job recorded ahead: before all of them.
        scheduler.SetLane(Lane::Uploads);
        CopyBuffer(src, dst, copies);
        scheduler.SetLane(Lane::Compute);
        return;
    }
    scheduler.EndRendering();

    // gow3: many regions (HLE copy shaders) are tracked as one bounding range per buffer:
    // conservative for barriers, and two tree lookups instead of two per region.
    const bool bounded = copies.size() > 4;
    u64 src_min = ~0ULL, src_max = 0, dst_min = ~0ULL, dst_max = 0;
    if (bounded) {
        for (const auto& copy : copies) {
            src_min = std::min<u64>(src_min, copy.srcOffset);
            src_max = std::max<u64>(src_max, copy.srcOffset + copy.size);
            dst_min = std::min<u64>(dst_min, copy.dstOffset);
            dst_max = std::max<u64>(dst_max, copy.dstOffset + copy.size);
        }
    }

    bool needs_flush{};
    if (bounded) {
        needs_flush = IsBufferAccessed(src, src_min, src_max - src_min) ||
                      IsBufferAccessed(dst, dst_min, dst_max - dst_min, true);
    } else {
        for (const auto& copy : copies) {
            needs_flush |= IsBufferAccessed(src, copy.srcOffset, copy.size);
            needs_flush |= IsBufferAccessed(dst, copy.dstOffset, copy.size, true);
        }
    }
    if (needs_flush) {
        FlushBarriers();
    }
    if (BarrierStatsEnabled()) {
        u64 bytes = 0;
        for (const auto& copy : copies) {
            bytes += copy.size;
        }
        NoteBarrierStat(1, bytes);
    }

    // gow3 24 Oct 2026 diagnostics: a region past either buffer's end is logged (the first 16);
    // with GPU checkpoints each copy is named in the device loss report. The Last of Us lost the
    // device between two copy-shader dispatches, where only such copies were recorded.
    for (const auto& copy : copies) {
        if (copy.srcOffset + copy.size > src->SizeBytes() ||
            copy.dstOffset + copy.size > dst->SizeBytes()) {
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                std::printf("Buffer copy past a buffer's end: %#llx+%#llx of %#llx (%#llx) -> "
                            "%#llx+%#llx of %#llx (%#llx)\n",
                            (unsigned long long)copy.srcOffset, (unsigned long long)copy.size,
                            (unsigned long long)src->SizeBytes(), (unsigned long long)src->CpuAddr(),
                            (unsigned long long)copy.dstOffset, (unsigned long long)copy.size,
                            (unsigned long long)dst->SizeBytes(), (unsigned long long)dst->CpuAddr());
                std::fflush(stdout);
            }
        }
    }
    if (instance.HasGpuCheckpoints()) {
        for (size_t i = 0; i < std::min<size_t>(copies.size(), 4); ++i) {
            scheduler.Checkpoint("copy", dst->CpuAddr() + copies[i].dstOffset,
                                 copies[i].size | u64(src->CpuAddr() + copies[i].srcOffset) << 24);
        }
    }
    scheduler.Record([src_handle = src->Handle(), dst_handle = dst->Handle(),
                      regions = scheduler.RecordData(copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBuffer(src_handle, dst_handle, regions.size(), regions.data());
    });

    if (bounded) {
        AccessBuffer(src, src_min, src_max - src_min, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
        AccessBuffer(dst, dst_min, dst_max - dst_min, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
        return;
    }
    for (const auto& copy : copies) {
        AccessBuffer(src, copy.srcOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
        AccessBuffer(dst, copy.dstOffset, copy.size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::FillBuffer(const VideoCore::Buffer* dst, u64 offset, u64 size, u32 value) {
    scheduler.EndRendering();

    if (IsBufferAccessed(dst, offset, size, true)) {
        FlushBarriers();
    }

    // gow3 diagnostics: as CopyBuffer.
    if (size != VK_WHOLE_SIZE && offset + size > dst->SizeBytes()) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            std::printf("Buffer fill past the buffer's end: %#llx+%#llx of %#llx (%#llx)\n",
                        (unsigned long long)offset, (unsigned long long)size,
                        (unsigned long long)dst->SizeBytes(), (unsigned long long)dst->CpuAddr());
            std::fflush(stdout);
        }
    }
    if (instance.HasGpuCheckpoints()) {
        scheduler.Checkpoint("fill", dst->CpuAddr() + offset, size);
    }
    scheduler.Record([handle = dst->Handle(), offset, size, value](vk::CommandBuffer cmdbuf) {
        cmdbuf.fillBuffer(handle, offset, size, value);
    });

    AccessBuffer(dst, offset, size, vk::PipelineStageFlagBits2::eClear,
                 vk::AccessFlagBits2::eTransferWrite);
}

void Runtime::InlineData(VideoCore::Buffer* dst, u64 offset, u32 value) {
    scheduler.EndRendering();

    if (IsBufferAccessed(dst, offset, sizeof(value), true)) {
        FlushBarriers();
    }

    scheduler.Record([handle = dst->Handle(), offset, value](vk::CommandBuffer cmdbuf) {
        cmdbuf.updateBuffer(handle, offset, sizeof(value), &value);
    });

    AccessBuffer(dst, offset, sizeof(value), vk::PipelineStageFlagBits2::eCopy,
                 vk::AccessFlagBits2::eTransferWrite);
}

bool Runtime::Transit(VideoCore::Image* image, vk::ImageLayout dst_layout,
                      vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access,
                      std::optional<VideoCore::SubresourceRange> subres_range) {
    BeforeImageAccess();
    if (scene_targets) scene_targets->NativeAccess(*image, dst_access);
    const size_t prev_num_barriers = static_cast<size_t>(image_barriers.size());
    // gow3 diagnostics (GOW3_TRACE_IMAGE=<hex guest address>): this image's transitions.
    static const u64 trace_address = [] {
        const char* env = std::getenv("GOW3_TRACE_IMAGE");
        return env ? std::strtoull(env, nullptr, 16) : 0ULL;
    }();
    const bool trace = trace_address && image->info.guest_address == trace_address;
    const auto before = image->backing->state;
    image->GetBarriers(image_barriers, dst_layout, dst_access, dst_stage, subres_range);
    if (trace) {
        static std::atomic<int> lines{0};
        if (lines.fetch_add(1) < 300) {
            std::printf("Trace image: transit %s/%s/%s -> %s/%s/%s, barrier %d, caller %p\n",
                        vk::to_string(before.layout).c_str(), vk::to_string(before.access_mask).c_str(),
                        vk::to_string(before.pl_stage).c_str(), vk::to_string(dst_layout).c_str(),
                        vk::to_string(dst_access).c_str(), vk::to_string(dst_stage).c_str(),
                        int(image_barriers.size() != prev_num_barriers), __builtin_return_address(0));
            std::fflush(stdout);
        }
    }
    return image_barriers.size() != prev_num_barriers;
}

Runtime::TransferMark::TransferMark(Runtime& runtime, const char* what,
                                    const VideoCore::Image& image) {
    profiler = GpuProfiler::Get();
    if (!profiler || !profiler->Records(&runtime.scheduler)) {
        profiler = nullptr;
        return;
    }
    resume = profiler->Current();
    const auto& info = image.info;
    const u64 key = (u64(reinterpret_cast<uintptr_t>(what)) << 20) ^
                    (u64(info.pixel_format) << 40) ^ (u64(info.size.width) << 16) ^
                    info.size.height ^ 0x7A5Full;
    profiler->Mark(key, [&] {
        return fmt::format("{} {} {}x{}", what, vk::to_string(info.pixel_format),
                           info.size.width, info.size.height);
    });
}

Runtime::TransferMark::~TransferMark() {
    if (profiler && resume) {
        profiler->Resume(resume);
    }
}

void Runtime::UploadImage(VideoCore::Image* dst, const VideoCore::Buffer* src,
                          std::span<const vk::BufferImageCopy> upload_copies) {
    SetBackingSamples(dst, dst->info.num_samples, false);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image upload", *dst};

    bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferWrite);
    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        needs_flush |= IsBufferAccessed(src, copy.bufferOffset, copy_size);
    }
    if (needs_flush) {
        FlushBarriers();
    }

    CheckImageCopies("upload", *dst, *src, upload_copies);
    if (instance.HasGpuCheckpoints()) {
        scheduler.Checkpoint("image upload", dst->info.guest_address,
                             src->CpuAddr() + (upload_copies.empty() ? 0 : upload_copies[0].bufferOffset));
    }
    scheduler.Record([src_handle = src->Handle(), image = dst->GetImage(),
                      regions = scheduler.RecordData(upload_copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyBufferToImage(src_handle, image, vk::ImageLayout::eTransferDstOptimal,
                                 regions.size(), regions.data());
    });

    for (const auto& copy : upload_copies) {
        const auto copy_size = BufferImageCopySize(copy, dst->info.pixel_format);
        AccessBuffer(src, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferRead);
    }

    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyAliasImage(VideoCore::Image* src, VideoCore::Image* dst,
                             const vk::Extent3D& extent) {
    SetBackingSamples(src, src->info.num_samples);
    SetBackingSamples(dst, dst->info.num_samples);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image alias copy", *dst};
    const u32 layers = std::min(src->info.resources.layers, dst->info.resources.layers);
    const vk::ImageCopy region{
        .srcSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = layers},
        .dstSubresource{.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = layers},
        .extent = extent,
    };
    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }
    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      region](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, region);
    });
}

void Runtime::DownloadImage(VideoCore::Image* src, const VideoCore::Buffer* dst,
                            std::span<const vk::BufferImageCopy> download_copies) {
    SetBackingSamples(src, src->info.num_samples);
    scheduler.EndRendering();
    const TransferMark mark{*this, "image download", *src};

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        needs_flush |= IsBufferAccessed(dst, copy.bufferOffset, copy_size, true);
    }
    if (needs_flush) {
        FlushBarriers();
    }

    CheckImageCopies("download", *src, *dst, download_copies);
    if (instance.HasGpuCheckpoints()) {
        scheduler.Checkpoint("image download", src->info.guest_address,
                             dst->CpuAddr() + (download_copies.empty() ? 0 : download_copies[0].bufferOffset));
    }
    scheduler.Record([image = src->GetImage(), buffer = dst->Handle(),
                      regions = scheduler.RecordData(download_copies)](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, buffer,
                                 regions.size(), regions.data());
    });

    for (const auto& copy : download_copies) {
        const auto copy_size = BufferImageCopySize(copy, src->info.pixel_format);
        AccessBuffer(dst, copy.bufferOffset, copy_size, vk::PipelineStageFlagBits2::eCopy,
                     vk::AccessFlagBits2::eTransferWrite);
    }
}

void Runtime::CopyImage(VideoCore::Image* src, VideoCore::Image* dst) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);

    // Format mismatch warning (safe but useful)
    if (src->info.pixel_format != dst->info.pixel_format) {
        LOG_DEBUG(Render_Vulkan,
                  "Copy between different formats: src={}, dst={}. "
                  "Result may be undefined.",
                  vk::to_string(src->info.pixel_format), vk::to_string(dst->info.pixel_format));
    }

    // gow3 24 Oct 2026: the copy covers what both images have. The source's size was used: a
    // depth target recreated smaller (ResolveDepthOverlap, D32S8 -> D32 after The Last of Us
    // unloaded a level's packages) took a copy past the end of the new image, and the device was
    // lost a moment later, every time at the same place.
    const u32 base_width = std::min(src->info.size.width, dst->info.size.width);
    const u32 base_height = std::min(src->info.size.height, dst->info.size.height);
    const u32 base_depth =
        dst->info.type == AmdGpu::ImageType::Color3D ? dst->info.size.depth : src->info.size.depth;
    if (src->info.size.width != dst->info.size.width ||
        src->info.size.height != dst->info.size.height) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            std::printf("Image copy between sizes: %ux%u %s -> %ux%u %s (copied %ux%u)\n",
                        src->info.size.width, src->info.size.height,
                        vk::to_string(src->info.pixel_format).c_str(), dst->info.size.width,
                        dst->info.size.height, vk::to_string(dst->info.pixel_format).c_str(),
                        base_width, base_height);
            std::fflush(stdout);
        }
    }

    // Match sample count before copying
    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    boost::container::small_vector<vk::ImageCopy, 8> regions;

    const vk::ImageAspectFlags src_aspect = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
    const vk::ImageAspectFlags dst_aspect = dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;

    const bool src_is_2d = ConvertImageType(src->info.type) == vk::ImageType::e2D;
    const bool src_is_3d = ConvertImageType(src->info.type) == vk::ImageType::e3D;

    const bool dst_is_2d = ConvertImageType(dst->info.type) == vk::ImageType::e2D;
    const bool dst_is_3d = ConvertImageType(dst->info.type) == vk::ImageType::e3D;

    const bool is_2d_to_3d = src_is_2d && dst_is_3d;
    const bool is_3d_to_2d = src_is_3d && dst_is_2d;
    const bool is_same_type = !is_2d_to_3d && !is_3d_to_2d;

    for (u32 mip = 0; mip < num_mips; ++mip) {
        const u32 mip_w = std::max(base_width >> mip, 1u);
        const u32 mip_h = std::max(base_height >> mip, 1u);
        const u32 mip_d = std::max(base_depth >> mip, 1u);

        const auto [src_layers, dst_layers] = SanitizeCopyLayers(src->info, dst->info, mip_d);

        vk::ImageCopy region{};
        region.srcSubresource.aspectMask = src_aspect;
        region.srcSubresource.mipLevel = mip;
        region.srcSubresource.baseArrayLayer = 0;
        region.dstSubresource.aspectMask = dst_aspect;
        region.dstSubresource.mipLevel = mip;
        region.dstSubresource.baseArrayLayer = 0;

        if (is_same_type) {
            // 2D->2D OR 3D->3D
            if (src_is_3d) {
                // 3D images must use layerCount=1
                region.srcSubresource.layerCount = 1;
                region.dstSubresource.layerCount = 1;
                region.extent = vk::Extent3D(mip_w, mip_h, mip_d);
            } else {
                // Array images
                const u32 copy_layers = std::min(src_layers, dst_layers);
                region.srcSubresource.layerCount = copy_layers;
                region.dstSubresource.layerCount = copy_layers;
                region.extent = vk::Extent3D(mip_w, mip_h, 1);
            }
        } else if (is_2d_to_3d) {
            // 2D array -> 3D volume
            region.srcSubresource.layerCount = src_layers;
            region.dstSubresource.layerCount = 1;
            region.extent = vk::Extent3D(mip_w, mip_h, src_layers);
        } else if (is_3d_to_2d) {
            // 3D volume -> 2D array
            region.srcSubresource.layerCount = 1;
            region.dstSubresource.layerCount = dst_layers;
            region.extent = vk::Extent3D(mip_w, mip_h, dst_layers);
        }

        regions.push_back(region);
    }

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      regions](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, regions);
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

/// gow3 14 Nov 2026: the bytes CopyImageWithBuffer stages for these images (the same levels and
/// sizes, at most 128 MiB), so the copy asks for a buffer of that size.
static u64 CopyWithBufferBytes(const VideoCore::Image* src, const VideoCore::Image* dst) {
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);
    const u32 num_layers = std::min(src->info.resources.layers, dst->info.resources.layers);
    u64 total = 0;
    for (u32 mip = 0; mip < num_mips; ++mip) {
        const vk::BufferImageCopy copy = {
            .imageSubresource{.aspectMask = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                              .mipLevel = mip,
                              .layerCount = num_layers},
            .imageExtent = {std::max(std::min(src->info.size.width, dst->info.size.width) >> mip, 1u),
                            std::max(std::min(src->info.size.height, dst->info.size.height) >> mip, 1u),
                            std::max(std::min(src->info.size.depth, dst->info.size.depth) >> mip, 1u)},
        };
        const u64 size = Common::AlignUp(BufferImageCopySize(copy, src->info.pixel_format), 16);
        if (total + size > 128_MB) {
            break;
        }
        total += size;
    }
    return std::max<u64>(total, 64_KB);
}

void Runtime::CopyImageWithBuffer(VideoCore::Image* src, VideoCore::Image* dst,
                                  const VideoCore::Buffer* buffer, u64 offset) {
    // gow3 3 Nov 2026: every level both images have, and the layers both have. Without
    // VK_KHR_maintenance8 (the Intel Arc B580) every depth and color copy comes here, and one
    // with mips stopped the game after the first cutscene (the assert allowed one level of
    // equal layers). Levels beyond the copy buffer's 128 MiB are left out.
    static constexpr u64 CopyBufferSize = 128_MB;
    const u32 num_mips = std::min(src->info.resources.levels, dst->info.resources.levels);
    const u32 num_layers = std::min(src->info.resources.layers, dst->info.resources.layers);

    SetBackingSamples(dst, dst->info.num_samples, false);
    SetBackingSamples(src, src->info.num_samples);

    boost::container::small_vector<vk::BufferImageCopy, 16> download_copies;
    boost::container::small_vector<vk::BufferImageCopy, 16> upload_copies;
    u64 copy_size = 0;
    for (u32 mip = 0; mip < num_mips; ++mip) {
        vk::BufferImageCopy buffer_copy = {
            .bufferOffset = offset + copy_size,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{
                .aspectMask = src->aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = num_layers,
            },
            .imageOffset = {0, 0, 0},
            // gow3 24 Oct 2026: what both images have (CopyImage).
            .imageExtent = {std::max(std::min(src->info.size.width, dst->info.size.width) >> mip, 1u),
                            std::max(std::min(src->info.size.height, dst->info.size.height) >> mip, 1u),
                            std::max(std::min(src->info.size.depth, dst->info.size.depth) >> mip, 1u)},
        };
        const u64 size = Common::AlignUp(BufferImageCopySize(buffer_copy, src->info.pixel_format), 16);
        if (copy_size + size > CopyBufferSize) {
            break;
        }
        download_copies.push_back(buffer_copy);
        buffer_copy.imageSubresource.aspectMask =
            dst->aspect_mask & ~vk::ImageAspectFlagBits::eStencil;
        upload_copies.push_back(buffer_copy);
        copy_size += size;
    }
    if (download_copies.empty()) {
        return;
    }

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    needs_flush |= IsBufferAccessed(buffer, offset, copy_size);
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      handle = buffer->Handle(), download_copies,
                      upload_copies](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImageToBuffer(src_image, vk::ImageLayout::eTransferSrcOptimal, handle,
                                 download_copies);
        const vk::MemoryBarrier2 post_copy_barrier = {
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .dependencyFlags = vk::DependencyFlagBits::eByRegion,
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &post_copy_barrier,
        });
        cmdbuf.copyBufferToImage(handle, dst_image, vk::ImageLayout::eTransferDstOptimal,
                                 upload_copies);
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyMip(VideoCore::Image* src, VideoCore::Image* dst, u32 mip, u32 slice) {
    const auto dst_dim = dst->info.props.is_block ? 2 : 0;
    const auto mip_block_w = std::max(dst->info.size.width >> (mip + dst_dim), 1u);
    const auto mip_block_h = std::max(dst->info.size.height >> (mip + dst_dim), 1u);
    const auto mip_block_p = std::max(dst->info.mips_layout[mip].pitch >> dst_dim, 1u);

    const auto src_dim = src->info.props.is_block ? 2 : 0;
    ASSERT(mip_block_w == (src->info.size.width >> src_dim));
    ASSERT(mip_block_h == (src->info.size.height >> src_dim));
    ASSERT(mip_block_p == (src->info.pitch >> src_dim));

    const auto [src_layers, dst_layers] =
        SanitizeCopyLayers(src->info, dst->info, src->info.size.depth);

    const vk::ImageCopy image_copy{
        .srcSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = src_layers,
        },
        .dstSubresource{
            .aspectMask = src->aspect_mask,
            .mipLevel = mip,
            .baseArrayLayer = slice,
            .layerCount = dst_layers,
        },
        .extent = {src->info.size.width, src->info.size.height, src->info.size.depth},
    };

    SetBackingSamples(dst, dst->info.num_samples);
    SetBackingSamples(src, src->info.num_samples);

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      image_copy](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, image_copy);
    });

    dst->flags |= (src->flags & VideoCore::ImageFlagBits::GpuModified);
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyColorAndDepth(VideoCore::Image* src, VideoCore::Image* dst) {
    if (src->info.num_samples == 1 && dst->info.num_samples == 1) {
        // gow3 24 Oct 2026: depth images of different formats (D32_SFLOAT_S8_UINT and
        // D32_SFLOAT: 8 and 4 bytes a texel on NVIDIA) go through the copy buffer as well: an
        // image copy between them is invalid (VUID-vkCmdCopyImage-srcImage-01548), and one came
        // right before The Last of Us lost the device at a level change, every time.
        const bool depth_formats_differ = src->info.props.is_depth && dst->info.props.is_depth &&
                                          src->info.pixel_format != dst->info.pixel_format;
        // gow3 28 Nov 2026: the buffer path copies every level and the layers both images have
        // (since 3 Nov), so depth arrays of other formats and layer counts are copied too. The
        // Last of Us draws a fixed light's shadow once and keeps it: when its shadow array grew
        // (D32_SFLOAT_S8_UINT 18 layers -> D32_SFLOAT 48) the dropped contents made a wall lamp's
        // light flicker in the Quarantine Zone. GOW3_DEPTH_COPY_SKIP=1: dropped as before.
        static const bool skip_differing = [] {
            const char* env = std::getenv("GOW3_DEPTH_COPY_SKIP");
            return env && env[0] == '1';
        }();
        if (depth_formats_differ && skip_differing &&
            (src->info.resources.levels != 1 || dst->info.resources.levels != 1 ||
             src->info.resources.layers != dst->info.resources.layers)) {
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                std::printf("Depth copy between formats skipped: %s %u levels %u layers -> %s %u "
                            "levels %u layers\n",
                            vk::to_string(src->info.pixel_format).c_str(), src->info.resources.levels,
                            src->info.resources.layers, vk::to_string(dst->info.pixel_format).c_str(),
                            dst->info.resources.levels, dst->info.resources.layers);
                std::fflush(stdout);
            }
        } else if (!depth_formats_differ && (instance.IsMaintenance8Supported() ||
                                             src->info.props.is_depth == dst->info.props.is_depth)) {
            CopyImage(src, dst);
        } else {
            // Perform depth from/to color copy using the intermediate copy buffer.
            // gow3 15 Nov 2026 (SpartanPort d698ec9): a buffer of the copy's size instead of
            // 128 MiB, in every mode. Most of these copies are one depth target (a few MiB); a
            // 128 MiB request each time wrapped the staging ring and waited on its fences.
            // GOW3_COPY_STAGING_SIZED=0 (launcher debug menu): 128 MiB as before, except in
            // the low video memory mode.
            static const bool sized = [] {
                const char* env = std::getenv("GOW3_COPY_STAGING_SIZED");
                return !(env && env[0] == '0');
            }();
            if (depth_formats_differ &&
                (src->info.resources.levels != dst->info.resources.levels ||
                 src->info.resources.layers != dst->info.resources.layers)) {
                static std::atomic<u32> logged{0};
                if (logged.fetch_add(1, std::memory_order_relaxed) < 8) {
                    std::printf("Depth copy between formats through a buffer: %s %u levels %u "
                                "layers -> %s %u levels %u layers\n",
                                vk::to_string(src->info.pixel_format).c_str(),
                                src->info.resources.levels, src->info.resources.layers,
                                vk::to_string(dst->info.pixel_format).c_str(),
                                dst->info.resources.levels, dst->info.resources.layers);
                    std::fflush(stdout);
                }
            }
            const u64 request =
                sized || LowVram::Enabled() ? CopyWithBufferBytes(src, dst) : u64(128_MB);
            const auto copy_ref =
                staging_pool.Request(request, VideoCore::MemoryType::DeviceLocal, 256);
            CopyImageWithBuffer(src, dst, copy_ref.buffer, copy_ref.offset);
        }
    } else if (src->info.num_samples == 1 && dst->info.num_samples > 1 &&
               dst->info.props.is_depth) {
        // Perform a rendering pass to transfer the channels of source as samples in dest.
        bool needs_flush =
            Transit(src, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);
        needs_flush |= Transit(dst, vk::ImageLayout::eDepthStencilAttachmentOptimal,
                               vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits2::eLateFragmentTests,
                               vk::AccessFlagBits2::eDepthStencilAttachmentWrite);
        if (needs_flush) {
            FlushBarriers();
        }

        blit_helper->ReinterpretColorAsMsDepth(
            dst->info.size.width, dst->info.size.height, dst->info.num_samples,
            src->info.pixel_format, dst->info.pixel_format, src->GetImage(), dst->GetImage());
    } else {
        LOG_WARNING(Render_Vulkan, "Unimplemented depth overlap copy");
    }
}

void Runtime::CopyDepthStencil(VideoCore::Image* src, VideoCore::Image* dst,
                               const VideoCore::SubresourceRange& sub_range) {
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto aspect_mask = src->aspect_mask & dst->aspect_mask;

    const vk::ImageCopy region = {
        .srcSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = sub_range.extent.layers,
        },
        .srcOffset = {0, 0, 0},
        .dstSubresource{
            .aspectMask = aspect_mask,
            .mipLevel = 0,
            .baseArrayLayer = sub_range.base.layer,
            .layerCount = sub_range.extent.layers,
        },
        .dstOffset = {0, 0, 0},
        // gow3 24 Oct 2026: what both images have (CopyImage).
        .extent = {std::min(src->info.size.width, dst->info.size.width),
                   std::min(src->info.size.height, dst->info.size.height), 1},
    };

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      region](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, region);
    });

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::CopyStencil(VideoCore::Image* src, VideoCore::Image* dst) {
    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const vk::ImageCopy region = {
        .srcSubresource{
            .aspectMask = vk::ImageAspectFlagBits::eStencil,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
        .srcOffset = {0, 0, 0},
        .dstSubresource{
            .aspectMask = vk::ImageAspectFlagBits::eStencil,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
        .dstOffset = {0, 0, 0},
        .extent = {std::min(src->info.size.width, dst->info.size.width),
                   std::min(src->info.size.height, dst->info.size.height), 1},
    };

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      region](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                         vk::ImageLayout::eTransferDstOptimal, region);
    });

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
}

void Runtime::CopyStencilToColor(VideoCore::Image* src, VideoCore::Image* dst) {
    const u32 width = std::min(src->info.size.width, dst->info.size.width);
    const u32 height = std::min(src->info.size.height, dst->info.size.height);
    const auto staging = staging_pool.Request(u64(width) * height, VideoCore::MemoryType::DeviceLocal);

    scheduler.EndRendering();

    bool needs_flush =
        Transit(src, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eCopy,
                vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal,
                           vk::PipelineStageFlagBits2::eCopy, vk::AccessFlagBits2::eTransferWrite);
    needs_flush |= IsBufferAccessed(staging.buffer, staging.offset, u64(width) * height);
    if (needs_flush) {
        FlushBarriers();
    }

    const vk::BufferImageCopy download = {
        .bufferOffset = staging.offset,
        .imageSubresource{
            .aspectMask = vk::ImageAspectFlagBits::eStencil,
            .mipLevel = 0,
            .baseArrayLayer = 0,
            .layerCount = 1,
        },
        .imageOffset = {0, 0, 0},
        .imageExtent = {width, height, 1},
    };
    auto upload = download;
    upload.imageSubresource.aspectMask = vk::ImageAspectFlagBits::eColor;

    scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                      handle = staging.buffer->Handle(), download,
                      upload](vk::CommandBuffer cmdbuf) {
        cmdbuf.copyImageToBuffer(src_image, vk::ImageLayout::eTransferSrcOptimal, handle, download);
        const vk::MemoryBarrier2 post_copy_barrier = {
            .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
            .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &post_copy_barrier,
        });
        cmdbuf.copyBufferToImage(handle, dst_image, vk::ImageLayout::eTransferDstOptimal, upload);
    });

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::ResolveImage(VideoCore::Image* src, VideoCore::Image* dst,
                           const VideoCore::SubresourceRange& src_range,
                           const VideoCore::SubresourceRange& dst_range) {
    SetBackingSamples(dst, 1, false);
    scheduler.EndRendering();

    const bool needs_resolve = src->backing->num_samples != 1;
    const auto dst_stage =
        needs_resolve ? vk::PipelineStageFlagBits2::eResolve : vk::PipelineStageFlagBits2::eCopy;

    bool needs_flush = Transit(src, vk::ImageLayout::eTransferSrcOptimal, dst_stage,
                               vk::AccessFlagBits2::eTransferRead);
    needs_flush |= Transit(dst, vk::ImageLayout::eTransferDstOptimal, dst_stage,
                           vk::AccessFlagBits2::eTransferWrite);
    if (needs_flush) {
        FlushBarriers();
    }

    const auto [src_layers, dst_layers] = SanitizeCopyLayers(src->info, dst->info, 1);
    if (!needs_resolve) {
        const vk::ImageCopy region = {
            .srcSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = src_range.base.layer,
                .layerCount = src_layers,
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = dst_range.base.layer,
                .layerCount = dst_layers,
            },
            .dstOffset = {0, 0, 0},
            .extent = {src->info.size.width, src->info.size.height, 1},
        };
        scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                          region](vk::CommandBuffer cmdbuf) {
            cmdbuf.copyImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                             vk::ImageLayout::eTransferDstOptimal, region);
        });
    } else {
        const vk::ImageResolve region = {
            .srcSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = src_range.base.layer,
                .layerCount = src_layers,
            },
            .srcOffset = {0, 0, 0},
            .dstSubresource{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .mipLevel = 0,
                .baseArrayLayer = dst_range.base.layer,
                .layerCount = dst_layers,
            },
            .dstOffset = {0, 0, 0},
            .extent = {src->info.size.width, src->info.size.height, 1},
        };
        scheduler.Record([src_image = src->GetImage(), dst_image = dst->GetImage(),
                          region](vk::CommandBuffer cmdbuf) {
            cmdbuf.resolveImage(src_image, vk::ImageLayout::eTransferSrcOptimal, dst_image,
                                vk::ImageLayout::eTransferDstOptimal, region);
        });
    }

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::ClearImage(VideoCore::Image* dst, const VideoCore::SubresourceRange& range,
                         const vk::ClearValue& clear_value) {
    scheduler.EndRendering();

    const bool needs_flush =
        Transit(dst, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eClear,
                vk::AccessFlagBits2::eTransferWrite, range);
    if (needs_flush) {
        FlushBarriers();
    }

    const vk::ImageSubresourceRange vk_range = {
        .aspectMask = vk::ImageAspectFlagBits::eColor,
        .baseMipLevel = range.base.level,
        .levelCount = range.extent.levels,
        .baseArrayLayer = range.base.layer,
        .layerCount = range.extent.layers,
    };
    scheduler.Record([image = dst->GetImage(), color = clear_value.color,
                      vk_range](vk::CommandBuffer cmdbuf) {
        cmdbuf.clearColorImage(image, vk::ImageLayout::eTransferDstOptimal, color, vk_range);
    });

    dst->flags |= VideoCore::ImageFlagBits::GpuModified;
    dst->flags &= ~VideoCore::ImageFlagBits::Dirty;
}

void Runtime::SetBackingSamples(VideoCore::Image* image, u32 num_samples, bool copy_backing) {
    BeforeImageAccess();
    auto& backing = image->backing;
    auto& backing_images = image->backing_images;
    const auto& info = image->info;
    if (!backing || backing->num_samples == num_samples) {
        return;
    }
    ASSERT_MSG(!image->info.props.is_depth, "Swapping samples is only valid for color images");
    VideoCore::Image::BackingImage* new_backing;
    auto it = std::ranges::find(backing_images, num_samples,
                                &VideoCore::Image::BackingImage::num_samples);
    if (it == backing_images.end()) {
        auto new_image_ci = backing->image.image_ci;
        new_image_ci.samples = LiverpoolToVK::NumSamples(num_samples, image->supported_samples);

        new_backing = &backing_images.emplace_back();
        new_backing->num_samples = num_samples;
        new_backing->image = VideoCore::UniqueImage{instance.GetDevice(), instance.GetAllocator()};
        new_backing->image.Create(new_image_ci);

        Vulkan::SetObjectName(instance.GetDevice(), new_backing->image.image,
                              "Image {}x{}x{} {} {} {:#x}:{:#x} L:{} M:{} S:{} (backing)",
                              info.size.width, info.size.height, info.size.depth,
                              AmdGpu::NameOf(info.tile_mode), vk::to_string(info.pixel_format),
                              info.guest_address, info.guest_size, info.resources.layers,
                              info.resources.levels, num_samples);
    } else {
        new_backing = std::addressof(*it);
    }

    if (copy_backing) {
        scheduler.EndRendering();
        ASSERT(image->info.resources.levels == 1 && image->info.resources.layers == 1);

        // Transition current backing to shader read layout
        Transit(image, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead);

        // Transition dest backing to color attachment layout, not caring of previous contents
        constexpr auto dst_stage = vk::PipelineStageFlagBits2::eColorAttachmentOutput;
        constexpr auto dst_access =
            vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite;
        constexpr auto dst_layout = vk::ImageLayout::eColorAttachmentOptimal;
        image_barriers.push_back(vk::ImageMemoryBarrier2{
            .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = dst_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = new_backing->image,
            .subresourceRange{
                .aspectMask = image->aspect_mask,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = image->info.resources.layers,
            },
        });
        FlushBarriers();

        // Copy between ms and non ms backing images
        blit_helper->CopyBetweenMsImages(
            info.size.width, info.size.height, new_backing->num_samples, info.pixel_format,
            backing->num_samples > 1, backing->image, new_backing->image);

        // Update current layout in tracker to new backings layout
        new_backing->state.layout = dst_layout;
        new_backing->state.access_mask = dst_access;
        new_backing->state.pl_stage = dst_stage;
    }

    backing = new_backing;
}

bool Runtime::IsBufferAccessed(const VideoCore::Buffer* handle, u64 offset, u64 size,
                               bool check_read_access) {
    const AddressRange range = {
        .resource = reinterpret_cast<u64>(handle),
        .range_start = offset,
        .range_end = offset + size - 1,
    };
    if (const Lane at = scheduler.CurrentLane(); at != Lane::Main) [[unlikely]] {
        SyncAheadTick();
        auto& tracker = ahead_barriers[static_cast<u32>(at) - 1].tracker;
        return tracker.FindRange(range, Access::Write) ||
               (check_read_access && tracker.FindRange(range, Access::Read));
    }
    bool has_access = barrier_tracker.FindRange(range, Access::Write);
    if (check_read_access && !has_access) {
        has_access |= barrier_tracker.FindRange(range, Access::Read) || ArePagesRead(range);
    }
    return has_access;
}

bool Runtime::ArePagesRead(const AddressRange& range) const {
    for (u64 block = range.range_start >> 18; block <= range.range_end >> 18; ++block) {
        const auto& entry = read_pages[ReadPagesIndex(range.resource, block)];
        if (entry.epoch == access_epoch && entry.resource == range.resource &&
            entry.block == block &&
            (entry.pages & PagesOf(block, range.range_start, range.range_end)) != 0) {
            return true;
        }
    }
    return false;
}

void Runtime::MarkPagesRead(const AddressRange& range) {
    for (u64 block = range.range_start >> 18; block <= range.range_end >> 18; ++block) {
        const u64 pages = PagesOf(block, range.range_start, range.range_end);
        auto& entry = read_pages[ReadPagesIndex(range.resource, block)];
        if (entry.epoch != access_epoch) {
            entry = {range.resource, static_cast<u32>(block), access_epoch, pages};
        } else if (entry.resource == range.resource && entry.block == block) {
            entry.pages |= pages;
        } else {
            barrier_tracker.InsertRange(
                {
                    .resource = range.resource,
                    .range_start = std::max(range.range_start, block << 18),
                    .range_end = std::min(range.range_end, (block << 18) + 0x3FFFF),
                },
                Access::Read);
        }
    }
}

bool Runtime::AheadEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("GOW3_COMPUTE_AHEAD");
        const bool on = !(env && env[0] == '0');
        std::printf("Compute ahead: %s\n",
                    on ? "asynchronous compute runs together before each submission's draws "
                         "(GOW3_COMPUTE_AHEAD=0: in order)"
                       : "off (GOW3_COMPUTE_AHEAD=0)");
        return on;
    }();
    return enabled;
}

namespace {
constexpr u32 AheadPageBits = 14;
constexpr u32 AheadAddressBits = 40;

bool Overlaps(const std::vector<Runtime::GuestRange>& list, VAddr lo, VAddr hi) {
    for (const auto& range : list) {
        if (range.lo < hi && lo < range.hi) {
            return true;
        }
    }
    return false;
}

/// Calls func(word, bits) for the words of a page bitmap that [lo, hi) covers.
template <typename Func>
void ForEachPageWord(VAddr lo, VAddr hi, Func&& func) {
    const u64 first = lo >> AheadPageBits, last = (hi - 1) >> AheadPageBits;
    for (u64 word = first >> 6; word <= last >> 6; ++word) {
        u64 bits = ~u64{0};
        if (word == first >> 6) {
            bits &= ~u64{0} << (first & 63);
        }
        if (word == last >> 6) {
            bits &= ~u64{0} >> (63 - (last & 63));
        }
        func(word, bits);
    }
}
} // namespace

void Runtime::SyncAheadTick() {
    const u64 tick = scheduler.CurrentTick();
    if (tick == ahead_tick) {
        return;
    }
    ahead_tick = tick;
    main_reads.clear();
    main_writes.clear();
    ahead_reads.clear();
    ahead_writes.clear();
    ahead_results.clear();
    ahead_uploads.clear();
    main_uses_ahead = false;
    late_pages.clear();
    main_pages.fill(0);
    main_write_pages.fill(0);
    ahead_write_pages.fill(0);
    ahead_used_pages.fill(0);
    job_reads.clear();
    job_writes.clear();
    main_read_memo.fill({});
    for (auto& lane : ahead_barriers) {
        lane.tracker.Clear();
        lane.barrier = vk::MemoryBarrier2{};
    }
}

void Runtime::NoteMainUse(VAddr lo, VAddr hi, bool written) {
    if (!main_uses_ahead && (Overlaps(ahead_writes, lo, hi) || Overlaps(ahead_uploads, lo, hi) ||
                             (written && Overlaps(ahead_reads, lo, hi)))) {
        main_uses_ahead = true;
        scheduler.MainUsesAhead();
    }
}

void Runtime::NoteMainRead(VAddr address, u64 size) {
    if (size == 0 || ahead_pages.empty() || (address + size) >> AheadAddressBits) {
        return;
    }
    SyncAheadTick();
    const VAddr end = address + size;
    // Draws one after another read the same buffers. (A lane that writes there after this read
    // finds it in main_reads, or its page in main_pages.)
    auto& memo = main_read_memo[((address >> 4) * 0x9E3779B97F4A7C15ull) >> 56];
    if (memo.lo == address && memo.hi >= end) {
        return;
    }
    memo = {address, end};
    bool shared = false, written = false;
    ForEachPageWord(address, end, [&](u64 word, u64 bits) {
        main_pages[word % main_pages.size()] |= bits;
        shared |= (ahead_pages[word] & bits) != 0;
        written |= (ahead_write_pages[word % ahead_write_pages.size()] & bits) != 0;
    });
    if (!shared) {
        return;
    }
    main_reads.push_back(memo);
    if (written) {
        NoteMainUse(address, end, false);
    }
}

bool Runtime::BeginAhead() {
    if (!ahead_enabled) {
        return false;
    }
    SyncAheadTick();
    if (ahead_pages.empty()) {
        ahead_pages.resize((u64{1} << (AheadAddressBits - AheadPageBits)) / 64);
        ahead_start = ahead_tick;
    }
    if (ahead_tick == ahead_start) {
        return false;
    }
    upload_in_order = false;
    job_reads.clear();
    job_writes.clear();
    scheduler.SetLane(Lane::Compute);
    return true;
}

bool Runtime::IsAhead() const {
    return scheduler.CurrentLane() == Lane::Compute;
}

bool Runtime::AddAhead(VAddr address, u64 size, bool written, std::span<const GuestRange> uploads) {
    SyncAheadTick();
    const VAddr end = address + size;
    const auto refuse = [&](AheadCount why) {
        ++ahead_counts[why];
        scheduler.SetLane(Lane::Main);
        return false;
    };
    if (size == 0 || end >> AheadAddressBits) {
        return size == 0 || refuse(LatePages);
    }
    // Which bytes of a page the main command buffer reads is only known from here on (uploads are
    // of whole 4 KiB pages, inside the same 16 KiB).
    bool late = false, main_wrote = false, main_read = false, used = false;
    const bool writes = written || !uploads.empty();
    ForEachPageWord(address, end, [&](u64 word, u64 bits) {
        const u64 at = word % main_pages.size();
        late |= (main_pages[at] & bits & ~ahead_pages[word]) != 0;
        main_wrote |= (main_write_pages[at] & bits) != 0;
        main_read |= (main_pages[at] & bits) != 0;
        used |= (ahead_used_pages[at] & bits) != 0;
        ahead_pages[word] |= bits;
        ahead_used_pages[at] |= bits;
        if (writes) {
            ahead_write_pages[at] |= bits;
        }
    });
    if (late) {
        constexpr u64 mask = (u64{1} << AheadPageBits) - 1;
        late_pages.push_back({address & ~mask, (end + mask) & ~mask});
    }
    if (Overlaps(late_pages, address, end)) {
        return refuse(LatePages);
    }
    if (main_wrote && Overlaps(main_writes, address, end)) {
        return refuse(ReadsMainWrite);
    }
    if (written && main_read && Overlaps(main_reads, address, end)) {
        return refuse(WritesMainRead);
    }
    // The results lane runs after every job: it must copy what the earlier one wrote.
    if (written && Overlaps(ahead_results, address, end)) {
        return refuse(WritesResult);
    }
    for (const auto& [lo, hi] : uploads) {
        if ((main_wrote && Overlaps(main_writes, lo, hi)) ||
            (main_read && Overlaps(main_reads, lo, hi)) || Overlaps(ahead_results, lo, hi)) {
            return refuse(UploadConflict);
        }
        upload_in_order = upload_in_order || (used && (Overlaps(ahead_writes, lo, hi) ||
                                                       Overlaps(ahead_reads, lo, hi)));
    }
    ahead_uploads.insert(ahead_uploads.end(), uploads.begin(), uploads.end());
    if (upload_in_order) {
        // (A later job's upload of these bytes comes after this one.)
        job_writes.insert(job_writes.end(), uploads.begin(), uploads.end());
    }
    (written ? job_writes : job_reads).push_back({address, end});
    return true;
}

void Runtime::EndAhead() {
    // (Of a job that came back to the main command buffer, its first uploads are ahead.)
    SyncAheadTick();
    ahead_reads.insert(ahead_reads.end(), job_reads.begin(), job_reads.end());
    ahead_writes.insert(ahead_writes.end(), job_writes.begin(), job_writes.end());
    if (IsAhead()) {
        ++ahead_counts[Moved];
        scheduler.SetLane(Lane::Main);
    }
    PrintAheadStats();
}

bool Runtime::WrittenAhead(VAddr address, u64 size) {
    if (!ahead_enabled) {
        return false;
    }
    SyncAheadTick();
    const VAddr end = address + size;
    return std::ranges::any_of(ahead_writes,
                               [&](const GuestRange& range) {
                                   return range.lo <= address && end <= range.hi;
                               }) &&
           !Overlaps(main_writes, address, end);
}

void Runtime::PrintAheadStats() {
    static const bool stats = [] {
        const char* env = std::getenv("GOW3_AHEAD_STATS");
        return env && env[0] == '1';
    }();
    if (!stats) {
        return;
    }
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds{5}) {
        return;
    }
    last = now;
    std::printf("Compute ahead (5 s): %llu jobs ahead; in order: %llu on memory the submission may "
                "have read, %llu read what it wrote, %llu write what it reads, %llu write a result "
                "on its way back, %llu upload over what is in use\n",
                (unsigned long long)ahead_counts[Moved], (unsigned long long)ahead_counts[LatePages],
                (unsigned long long)ahead_counts[ReadsMainWrite],
                (unsigned long long)ahead_counts[WritesMainRead],
                (unsigned long long)ahead_counts[WritesResult],
                (unsigned long long)ahead_counts[UploadConflict]);
    if (const u64 count = scheduler.async_submits.exchange(0)) {
        std::printf("Asynchronous compute (5 s): %llu submissions next to the draws, %llu before "
                    "them, %llu after binding memory\n",
                    (unsigned long long)(count - scheduler.async_waits.load()),
                    (unsigned long long)scheduler.async_waits.exchange(0),
                    (unsigned long long)scheduler.async_binds.exchange(0));
    }
    ahead_counts = {};
}

void Runtime::AccessAhead(const AddressRange& range, vk::PipelineStageFlags2 stage, bool read,
                          bool write, vk::AccessFlags2 write_access) {
    SyncAheadTick();
    auto& lane = ahead_barriers[static_cast<u32>(scheduler.CurrentLane()) - 1];
    if (write) {
        lane.tracker.InsertRange(range, Access::Write);
    }
    if (read) {
        lane.tracker.InsertRange(range, Access::Read);
    }
    lane.barrier.srcStageMask |= stage;
    lane.barrier.srcAccessMask |= write_access;
}

void Runtime::AccessBuffer(const VideoCore::Buffer* handle, u64 offset, u64 size,
                           vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                           bool whole) {
    AddressRange range = {
        .resource = reinterpret_cast<u64>(handle),
        .range_start = offset,
        .range_end = offset + size - 1,
    };

    constexpr static vk::AccessFlags2 READ_MASK =
        vk::AccessFlagBits2::eIndirectCommandRead | vk::AccessFlagBits2::eIndexRead | vk::AccessFlagBits2::eVertexAttributeRead |
        vk::AccessFlagBits2::eUniformRead | vk::AccessFlagBits2::eShaderRead |
        vk::AccessFlagBits2::eColorAttachmentRead |
        vk::AccessFlagBits2::eDepthStencilAttachmentRead | vk::AccessFlagBits2::eTransferRead |
        vk::AccessFlagBits2::eMemoryRead;

    constexpr static vk::AccessFlags2 WRITE_MASK =
        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eColorAttachmentWrite |
        vk::AccessFlagBits2::eDepthStencilAttachmentWrite | vk::AccessFlagBits2::eTransferWrite |
        vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eTransformFeedbackWriteEXT;

    if (scheduler.CurrentLane() != Lane::Main) [[unlikely]] {
        AccessAhead(range, src_stage, bool(src_access & READ_MASK), bool(src_access & WRITE_MASK),
                    src_access & WRITE_MASK);
        if (scheduler.CurrentLane() == Lane::Results && handle->is_guest_memory) {
            const VAddr address = handle->CpuAddr() + offset;
            ahead_results.push_back({address, address + size});
        }
        return;
    }
    if (whole && ahead_enabled && handle->is_guest_memory) {
        // Reads through device addresses: they may be of anything the jobs wrote there.
        SyncAheadTick();
        NoteMainUse(handle->CpuAddr(), handle->CpuAddr() + handle->SizeBytes(), false);
    }
    if (ahead_enabled && handle->is_guest_memory && !whole) {
        const VAddr address = handle->CpuAddr() + offset;
        if (src_access & WRITE_MASK) {
            SyncAheadTick();
            main_writes.push_back({address, address + size});
            ForEachPageWord(address, address + size, [&](u64 word, u64 bits) {
                main_write_pages[word % main_write_pages.size()] |= bits;
            });
            NoteMainUse(address, address + size, true);
        } else {
            NoteMainRead(address, size);
        }
    }

    // gow3: reads are tracked at 4 KiB granularity. Constant data comes from ring allocations
    // at a new offset every draw; rounded, they land in ranges already present and the
    // insert returns early instead of growing the tree until the next barrier flush.
    // Wider read ranges only add barriers, never drop one.
    if (!(src_access & WRITE_MASK) && !Gow3Toggle::Disabled(Gow3Toggle::CoarseReadTracking)) {
        range.range_start &= ~u64{0xFFF};
        range.range_end |= 0xFFF;
        static const bool pages = [] {
            const char* env = std::getenv("GOW3_READ_PAGES");
            return !(env && env[0] == '0');
        }();
        if (pages && (src_access & READ_MASK) &&
            range.range_end - range.range_start < MaxReadPagesSize) {
            MarkPagesRead(range);
            memory_barrier.srcStageMask |= src_stage;
            return;
        }
    }
    const auto insert = [&](Access access) {
        if (Gow3Toggle::Disabled(Gow3Toggle::AccessMemo)) {
            barrier_tracker.InsertRange(range, access);
            return;
        }
        u64 hash = range.resource ^ range.range_start * 0x9E3779B97F4A7C15ull ^
                   range.range_end << 13 ^ u64(access) << 61;
        hash = (hash ^ hash >> 31) * 0xFF51AFD7ED558CCDull;
        auto& memo = access_memo[(hash ^ hash >> 29) % access_memo.size()];
        if (memo.epoch == access_epoch && memo.resource == range.resource &&
            memo.start == range.range_start && memo.end == range.range_end &&
            memo.access == u32(access)) {
            return;
        }
        barrier_tracker.InsertRange(range, access);
        memo = {range.resource, range.range_start, range.range_end, access_epoch, u32(access)};
    };
    if (src_access & WRITE_MASK) {
        insert(Access::Write);
    }
    if (src_access & READ_MASK) {
        insert(Access::Read);
    }

    memory_barrier.srcStageMask |= src_stage;
    memory_barrier.srcAccessMask |= src_access & WRITE_MASK;
}

bool BarrierStatsEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("GOW3_BARRIER_STATS");
        return env && env[0] == '1';
    }();
    return enabled;
}

void NoteBarrierStat(int kind, u64 bytes) {
    struct Entry {
        u64 barriers = 0, copies = 0, bytes = 0;
    };
    static std::unordered_map<u64, Entry> per_shader;
    static auto last = std::chrono::steady_clock::now();
    auto& entry = per_shader[g_barrier_stats_shader];
    (kind == 0 ? entry.barriers : entry.copies) += 1;
    entry.bytes += bytes;
    if (const auto now = std::chrono::steady_clock::now(); now - last >= std::chrono::seconds{5}) {
        last = now;
        std::vector<std::pair<u64, u64>> order;
        for (const auto& [shader, e] : per_shader) {
            order.emplace_back(e.barriers + e.copies, shader);
        }
        std::ranges::sort(order, std::greater{});
        std::string text;
        for (size_t i = 0; i < std::min<size_t>(order.size(), 10); ++i) {
            const auto& e = per_shader[order[i].second];
            text += fmt::format(" {:08x}: {} barriers, {} copies ({} KB);", order[i].second,
                                e.barriers, e.copies, e.bytes >> 10);
        }
        std::printf("Barrier stats (5 s, by shader being recorded, 0 = none):%s\n", text.c_str());
        std::fflush(stdout);
        per_shader.clear();
    }
}

void Runtime::FlushBarriers() {
    if (const Lane at = scheduler.CurrentLane(); at != Lane::Main) [[unlikely]] {
        auto& lane = ahead_barriers[static_cast<u32>(at) - 1];
        if (lane.barrier.srcStageMask) {
            lane.barrier.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands;
            lane.barrier.dstAccessMask =
                vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
            scheduler.Record([barrier = lane.barrier](vk::CommandBuffer cmdbuf) {
                cmdbuf.pipelineBarrier2(
                    vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
            });
        }
        lane.tracker.Clear();
        lane.barrier = vk::MemoryBarrier2{};
        return;
    }
    BeforeImageAccess();
    vk::DependencyInfo dep_info{};

    if (memory_barrier.srcStageMask) {
        dep_info.pMemoryBarriers = &memory_barrier;
        dep_info.memoryBarrierCount = 1U;
    }
    if (!image_barriers.empty()) {
        dep_info.pImageMemoryBarriers = image_barriers.data();
        dep_info.imageMemoryBarrierCount = static_cast<u32>(image_barriers.size());
    }

    if ((dep_info.memoryBarrierCount || dep_info.imageMemoryBarrierCount) && BarrierStatsEnabled()) {
        NoteBarrierStat(0);
    }
    if (!dep_info.memoryBarrierCount && !dep_info.imageMemoryBarrierCount) {
        return;
    }

    scheduler.EndRendering();
    scheduler.Record([memory = memory_barrier, has_memory = dep_info.memoryBarrierCount != 0,
                      images = scheduler.RecordData(std::span<const vk::ImageMemoryBarrier2>(
                          image_barriers.data(), image_barriers.size()))](vk::CommandBuffer cmdbuf) {
        const vk::DependencyInfo info = {
            .memoryBarrierCount = has_memory ? 1U : 0U,
            .pMemoryBarriers = has_memory ? &memory : nullptr,
            .imageMemoryBarrierCount = static_cast<u32>(images.size()),
            .pImageMemoryBarriers = images.data(),
        };
        cmdbuf.pipelineBarrier2(info);
    });

    memory_barrier.srcStageMask = vk::PipelineStageFlagBits2::eNone;
    memory_barrier.srcAccessMask = vk::AccessFlagBits2::eNone;

    image_barriers.clear();
    barrier_tracker.Clear();
    ++access_epoch;
}

} // namespace Vulkan
