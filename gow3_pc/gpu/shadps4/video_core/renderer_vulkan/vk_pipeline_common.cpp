// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <span>

#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>

#include "shader_recompiler/resource.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_pipeline_common.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

Pipeline::Pipeline(const Instance& instance_, Scheduler& scheduler_, DescriptorHeap& desc_heap_,
                   const Shader::Profile& profile_, vk::PipelineCache pipeline_cache,
                   bool is_compute_ /*= false*/)
    : instance{instance_}, scheduler{scheduler_}, desc_heap{desc_heap_}, profile{profile_},
      is_compute{is_compute_} {}

Pipeline::~Pipeline() = default;


void Pipeline::BindResources(DescriptorWrites& set_writes,
                             const Shader::PushData& push_data) const {
    const auto bind_point =
        IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics;
    const auto stage_flags = IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    const vk::PipelineLayout layout = *pipeline_layout;
    scheduler.Record([layout, stage_flags, push_data](vk::CommandBuffer cmdbuf) {
        cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
    });

    // Bind descriptor set.
    if (set_writes.empty()) {
        return;
    }

    if (uses_push_descriptors) {
        if (!scheduler.IsRecordingDeferred()) {
            scheduler.Record([&](vk::CommandBuffer cmdbuf) {
                cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, set_writes);
            });
            return;
        }
        // Writes and the infos they point to are laid out in the recording chunk, with the
        // pointers already aimed at those copies: the command only carries a span. One
        // reservation and one array per kind of info (after DriveClub's #416), not one copy
        // per write.
        size_t num_buffers = 0, num_images = 0, num_views = 0;
        for (const auto& write : set_writes) {
            num_buffers += write.pBufferInfo ? write.descriptorCount : 0;
            num_images += write.pImageInfo ? write.descriptorCount : 0;
            num_views += write.pTexelBufferView ? write.descriptorCount : 0;
        }
        scheduler.ReserveRecordData(set_writes.size() * sizeof(vk::WriteDescriptorSet) +
                                    num_buffers * sizeof(vk::DescriptorBufferInfo) +
                                    num_images * sizeof(vk::DescriptorImageInfo) +
                                    num_views * sizeof(vk::BufferView) + 128);
        auto* patched = scheduler.AllocateRecordArray<vk::WriteDescriptorSet>(set_writes.size());
        std::memcpy(patched, set_writes.data(), set_writes.size() * sizeof(vk::WriteDescriptorSet));
        auto* buffer_dst = scheduler.AllocateRecordArray<vk::DescriptorBufferInfo>(num_buffers);
        auto* image_dst = scheduler.AllocateRecordArray<vk::DescriptorImageInfo>(num_images);
        auto* view_dst = scheduler.AllocateRecordArray<vk::BufferView>(num_views);
        for (size_t i = 0; i < set_writes.size(); ++i) {
            auto& write = patched[i];
            const u32 count = write.descriptorCount;
            if (write.pBufferInfo) {
                std::memcpy(buffer_dst, write.pBufferInfo, count * sizeof(vk::DescriptorBufferInfo));
                write.pBufferInfo = buffer_dst;
                buffer_dst += count;
            }
            if (write.pImageInfo) {
                std::memcpy(image_dst, write.pImageInfo, count * sizeof(vk::DescriptorImageInfo));
                write.pImageInfo = image_dst;
                image_dst += count;
            }
            if (write.pTexelBufferView) {
                std::memcpy(view_dst, write.pTexelBufferView, count * sizeof(vk::BufferView));
                write.pTexelBufferView = view_dst;
                view_dst += count;
            }
        }
        const std::span<const vk::WriteDescriptorSet> writes{patched, set_writes.size()};
        scheduler.Record([bind_point, layout, writes](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushDescriptorSetKHR(bind_point, layout, 0, writes);
        });
        return;
    }

    // Descriptor set updates are device calls: they stay on this thread.
    const auto desc_set = desc_heap.Commit(*desc_layout);
    for (auto& set_write : set_writes) {
        set_write.dstSet = desc_set;
    }
    instance.GetDevice().updateDescriptorSets(set_writes, {});
    scheduler.Record([bind_point, layout, desc_set](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindDescriptorSets(bind_point, layout, 0, desc_set, {});
    });
}

void Pipeline::BuildPushTemplate(std::span<const vk::DescriptorSetLayoutBinding> bindings) {
    static const bool enabled = [] {
        const char* env = std::getenv("GOW3_PUSH_TEMPLATES");
        return !(env && env[0] == '0');
    }();
    if (!enabled || !uses_push_descriptors || bindings.empty()) {
        return;
    }
    static_assert(sizeof(vk::DescriptorBufferInfo) == sizeof(vk::DescriptorImageInfo) &&
                  alignof(vk::DescriptorBufferInfo) == alignof(vk::DescriptorImageInfo));
    constexpr size_t InfoSize = sizeof(vk::DescriptorBufferInfo);
    const auto is_buffer = [](vk::DescriptorType type) {
        return type == vk::DescriptorType::eUniformBuffer ||
               type == vk::DescriptorType::eStorageBuffer;
    };
    u32 num_buffers = 0;
    for (const auto& binding : bindings) {
        if (binding.descriptorCount != 1) {
            return; // (mip levels as an array: their number is the image's)
        }
        num_buffers += is_buffer(binding.descriptorType);
    }
    boost::container::small_vector<vk::DescriptorUpdateTemplateEntry, 64> entries;
    u32 buffer = 0, image = num_buffers;
    for (const auto& binding : bindings) {
        entries.push_back({
            .dstBinding = binding.binding,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = binding.descriptorType,
            .offset = (is_buffer(binding.descriptorType) ? buffer++ : image++) * InfoSize,
            .stride = InfoSize,
        });
    }
    auto [result, made] = instance.GetDevice().createDescriptorUpdateTemplateUnique({
        .descriptorUpdateEntryCount = static_cast<u32>(entries.size()),
        .pDescriptorUpdateEntries = entries.data(),
        .templateType = vk::DescriptorUpdateTemplateType::ePushDescriptorsKHR,
        .pipelineBindPoint =
            IsCompute() ? vk::PipelineBindPoint::eCompute : vk::PipelineBindPoint::eGraphics,
        .pipelineLayout = *pipeline_layout,
        .set = 0,
    });
    if (result != vk::Result::eSuccess) {
        return;
    }
    push_template = std::move(made);
    push_buffers = num_buffers;
    push_images = image - num_buffers;
}

void Pipeline::PushResources(std::span<const vk::DescriptorBufferInfo> buffers,
                             std::span<const vk::DescriptorImageInfo> images,
                             const Shader::PushData& push_data) const {
    ASSERT_MSG(buffers.size() == push_buffers && images.size() == push_images,
               "{} buffers and {} images bound, the pipeline has {} and {}", buffers.size(),
               images.size(), push_buffers, push_images);
    const auto stage_flags = IsCompute() ? vk::ShaderStageFlagBits::eCompute : AllGraphicsStageBits;
    const vk::PipelineLayout layout = *pipeline_layout;
    const vk::DescriptorUpdateTemplate update = *push_template;
    if (!scheduler.IsRecordingDeferred()) {
        boost::container::small_vector<std::byte, 2048> infos(buffers.size_bytes() +
                                                              images.size_bytes());
        std::memcpy(infos.data(), buffers.data(), buffers.size_bytes());
        std::memcpy(infos.data() + buffers.size_bytes(), images.data(), images.size_bytes());
        // As const void*: any other pointer type picks Vulkan-Hpp's overload that takes the data
        // by reference, and the driver would read the pointer itself as descriptors.
        const void* data = infos.data();
        scheduler.Record([&](vk::CommandBuffer cmdbuf) {
            cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
            cmdbuf.pushDescriptorSetWithTemplateKHR(update, layout, 0, data);
        });
        return;
    }
    scheduler.ReserveRecordData(buffers.size_bytes() + images.size_bytes() + 16);
    auto* infos = scheduler.AllocateRecordArray<vk::DescriptorBufferInfo>(buffers.size() +
                                                                          images.size());
    std::memcpy(static_cast<void*>(infos), buffers.data(), buffers.size_bytes());
    std::memcpy(static_cast<void*>(infos + buffers.size()), images.data(), images.size_bytes());
    scheduler.Record([layout, stage_flags, update, push_data,
                      data = static_cast<const void*>(infos)](vk::CommandBuffer cmdbuf) {
        cmdbuf.pushConstants(layout, stage_flags, 0u, sizeof(push_data), &push_data);
        cmdbuf.pushDescriptorSetWithTemplateKHR(update, layout, 0, data);
    });
}

std::string Pipeline::GetDebugString() const {
    std::string stage_desc;
    for (const auto& stage : stages) {
        if (stage) {
            const auto shader_name = PipelineCache::GetShaderName(stage->hw_stage, stage->pgm_hash);
            if (stage_desc.empty()) {
                stage_desc = shader_name;
            } else {
                stage_desc = fmt::format("{},{}", stage_desc, shader_name);
            }
        }
    }
    return stage_desc;
}

} // namespace Vulkan
