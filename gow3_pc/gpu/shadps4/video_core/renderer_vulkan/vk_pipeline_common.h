// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "shader_recompiler/profile.h"
#include "shader_recompiler/resource.h"
#include "shader_recompiler/runtime_info.h"
#include "video_core/renderer_vulkan/vk_common.h"

#include <boost/container/small_vector.hpp>

namespace Shader {
struct Info;
struct PushData;
} // namespace Shader

namespace Vulkan {

static constexpr auto AllGraphicsStageBits =
    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eTessellationControl |
    vk::ShaderStageFlagBits::eTessellationEvaluation | vk::ShaderStageFlagBits::eGeometry |
    vk::ShaderStageFlagBits::eFragment;

class Instance;
class Scheduler;
class DescriptorHeap;

/// gow3 23 Nov 2026: the descriptor type of a shader buffer binding; the flat buffer is a uniform
/// buffer under Shader::FlatbufUniform (runtime_info.h), like its SPIR-V declaration.
inline vk::DescriptorType BufferDescriptorType(const Shader::BufferResource& buffer) {
    return buffer.IsUniform() ? vk::DescriptorType::eUniformBuffer
                              : vk::DescriptorType::eStorageBuffer;
}

class Pipeline {
public:
    Pipeline(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
             const Shader::Profile& profile, vk::PipelineCache pipeline_cache,
             bool is_compute = false);
    virtual ~Pipeline();

    vk::Pipeline Handle() const noexcept {
        return *pipeline;
    }

    vk::PipelineLayout GetLayout() const noexcept {
        return *pipeline_layout;
    }

    auto GetStages() const {
        static_assert(static_cast<u32>(Shader::SwStage::Compute) == Shader::MaxStageTypes - 1);
        if (is_compute) {
            return std::span{stages.cend() - 1, stages.cend()};
        } else {
            return std::span{stages.cbegin(), stages.cend() - 1};
        }
    }

    const Shader::Info& GetStage(Shader::SwStage stage) const noexcept {
        return *stages[u32(stage)];
    }

    bool IsCompute() const {
        return is_compute;
    }

    /// gow3: scheduler tick of the last draw or dispatch that took it (the warm-up order).
    mutable u64 last_use = 0;

    using DescriptorWrites = std::vector<vk::WriteDescriptorSet>;
    void BindResources(DescriptorWrites& set_writes, const Shader::PushData& push_data) const;

    /// gow3 24 Dec 2026: whether PushResources() binds its descriptors (then no DescriptorWrites
    /// are needed): push descriptors, one of each, their template made with the layout.
    [[nodiscard]] bool HasPushTemplate() const noexcept {
        return bool(push_template);
    }
    /// The infos of every buffer and of every image and sampler, each in the order of the binding
    /// numbers, as the driver reads them (vkCmdPushDescriptorSetWithTemplate): one copy per draw,
    /// not a VkWriteDescriptorSet each.
    void PushResources(std::span<const vk::DescriptorBufferInfo> buffers,
                       std::span<const vk::DescriptorImageInfo> images,
                       const Shader::PushData& push_data) const;

protected:
    /// After the pipeline layout: `bindings` as given to the descriptor set layout.
    void BuildPushTemplate(std::span<const vk::DescriptorSetLayoutBinding> bindings);

    [[nodiscard]] std::string GetDebugString() const;

    const Instance& instance;
    Scheduler& scheduler;
    DescriptorHeap& desc_heap;
    const Shader::Profile& profile;
    vk::UniquePipeline pipeline;
    vk::UniquePipelineLayout pipeline_layout;
    vk::UniqueDescriptorSetLayout desc_layout;
    std::array<const Shader::Info*, Shader::MaxStageTypes> stages{};
    bool uses_push_descriptors{};
    vk::UniqueDescriptorUpdateTemplate push_template;
    u32 push_buffers = 0, push_images = 0; ///< infos push_template reads
    bool is_compute;
};

} // namespace Vulkan
