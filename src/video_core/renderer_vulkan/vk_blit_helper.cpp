// Copyright 2022-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <optional>
#include <fmt/format.h>

#include "common/hash.h"
#include "common/settings.h"
#include "common/vector_math.h"
#include "video_core/renderer_vulkan/vk_blit_helper.h"
#include "video_core/renderer_vulkan/vk_descriptor_update_queue.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_render_manager.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_texture_runtime.h"

#include "video_core/host_shaders/format_reinterpreter/color16_reinterpret_frag.h"
#include "video_core/host_shaders/format_reinterpreter/vulkan_d24s8_to_rgba8_comp.h"
#include "video_core/host_shaders/format_reinterpreter/vulkan_d24s8_to_rgba8_ms_comp.h"
#include "video_core/host_shaders/full_screen_triangle_vert.h"
#include "video_core/host_shaders/vulkan_blit_depth_stencil_frag.h"
#include "video_core/host_shaders/vulkan_depth_to_buffer_comp.h"

// Texture filtering shader includes
#include "video_core/host_shaders/texture_filtering/bicubic_frag.h"
#include "video_core/host_shaders/texture_filtering/mmpx_frag.h"
#include "video_core/host_shaders/texture_filtering/pass_through_frag.h"
#include "video_core/host_shaders/texture_filtering/refine_frag.h"
#include "video_core/host_shaders/texture_filtering/scale_force_frag.h"
#include "video_core/host_shaders/texture_filtering/x_gradient_frag.h"
#include "video_core/host_shaders/texture_filtering/xbrz_freescale_frag.h"
#include "video_core/host_shaders/texture_filtering/y_gradient_frag.h"
#include "vk_blit_helper.h"

#include <bit>

namespace Vulkan {

using Settings::TextureFilter;
using VideoCore::PixelFormat;

namespace {
struct PushConstants {
    std::array<float, 2> tex_scale;
    std::array<float, 2> tex_offset;
};

struct ComputeInfo {
    Common::Vec2i src_offset;
    Common::Vec2i dst_offset;
    Common::Vec2i src_extent;
};

inline constexpr vk::PushConstantRange COMPUTE_PUSH_CONSTANT_RANGE{
    .stageFlags = vk::ShaderStageFlagBits::eCompute,
    .offset = 0,
    .size = sizeof(ComputeInfo),
};

constexpr std::array<vk::DescriptorSetLayoutBinding, 3> COMPUTE_BINDINGS = {{
    {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
    {1, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
    {2, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
}};

constexpr std::array<vk::DescriptorSetLayoutBinding, 3> COMPUTE_BUFFER_BINDINGS = {{
    {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
    {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
    {2, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
}};

constexpr std::array<vk::DescriptorSetLayoutBinding, 2> TWO_TEXTURES_BINDINGS = {{
    {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
    {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
}};

// Texture filtering descriptor set bindings
constexpr std::array<vk::DescriptorSetLayoutBinding, 1> SINGLE_TEXTURE_BINDINGS = {{
    {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
}};

constexpr std::array<vk::DescriptorSetLayoutBinding, 3> THREE_TEXTURES_BINDINGS = {{
    {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
    {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
    {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
}};

// Note: Removed FILTER_UTILITY_BINDINGS as texture filtering doesn't need shadow buffers

// Push constant structure for texture filtering
struct FilterPushConstants {
    std::array<float, 2> tex_scale;
    std::array<float, 2> tex_offset;
    float res_scale; // For xBRZ filter
};

inline constexpr vk::PushConstantRange FILTER_PUSH_CONSTANT_RANGE{
    .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
    .offset = 0,
    .size = sizeof(FilterPushConstants),
};

constexpr std::array COLOR16_FORMATS = {PixelFormat::RGB565, PixelFormat::RGB5A1,
                                        PixelFormat::RGBA4};

std::optional<std::size_t> Color16Index(PixelFormat format) {
    const auto it = std::find(COLOR16_FORMATS.begin(), COLOR16_FORMATS.end(), format);
    if (it == COLOR16_FORMATS.end()) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(it - COLOR16_FORMATS.begin());
}

inline constexpr vk::PushConstantRange PUSH_CONSTANT_RANGE{
    .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
    .offset = 0,
    .size = sizeof(PushConstants),
};
constexpr vk::PipelineVertexInputStateCreateInfo PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO{
    .vertexBindingDescriptionCount = 0,
    .pVertexBindingDescriptions = nullptr,
    .vertexAttributeDescriptionCount = 0,
    .pVertexAttributeDescriptions = nullptr,
};
constexpr vk::PipelineInputAssemblyStateCreateInfo PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO{
    .topology = vk::PrimitiveTopology::eTriangleList,
    .primitiveRestartEnable = VK_FALSE,
};
constexpr vk::PipelineViewportStateCreateInfo PIPELINE_VIEWPORT_STATE_CREATE_INFO{
    .viewportCount = 1,
    .pViewports = nullptr,
    .scissorCount = 1,
    .pScissors = nullptr,
};
constexpr vk::PipelineRasterizationStateCreateInfo PIPELINE_RASTERIZATION_STATE_CREATE_INFO{
    .depthClampEnable = VK_FALSE,
    .rasterizerDiscardEnable = VK_FALSE,
    .polygonMode = vk::PolygonMode::eFill,
    .cullMode = vk::CullModeFlagBits::eBack,
    .frontFace = vk::FrontFace::eClockwise,
    .depthBiasEnable = VK_FALSE,
    .depthBiasConstantFactor = 0.0f,
    .depthBiasClamp = 0.0f,
    .depthBiasSlopeFactor = 0.0f,
    .lineWidth = 1.0f,
};
template <u8 sample_count>
inline constexpr vk::PipelineMultisampleStateCreateInfo PIPELINE_MULTISAMPLE_STATE_CREATE_INFO{
    .rasterizationSamples = static_cast<vk::SampleCountFlagBits>(sample_count),
    .sampleShadingEnable = sample_count > 1 ? vk::True : vk::False,
    .minSampleShading = sample_count > 1 ? 1.0f : 0.0f,
    .pSampleMask = nullptr,
    .alphaToCoverageEnable = VK_FALSE,
    .alphaToOneEnable = VK_FALSE,
};

const std::array<vk::PipelineMultisampleStateCreateInfo, 5> PIPELINE_MULTISAMPLE_STATE_CREATE_INFOS{
    PIPELINE_MULTISAMPLE_STATE_CREATE_INFO<1>,  PIPELINE_MULTISAMPLE_STATE_CREATE_INFO<2>,
    PIPELINE_MULTISAMPLE_STATE_CREATE_INFO<4>,  PIPELINE_MULTISAMPLE_STATE_CREATE_INFO<8>,
    PIPELINE_MULTISAMPLE_STATE_CREATE_INFO<16>,
};

constexpr std::array DYNAMIC_STATES{
    vk::DynamicState::eViewport,
    vk::DynamicState::eScissor,
};
constexpr vk::PipelineDynamicStateCreateInfo PIPELINE_DYNAMIC_STATE_CREATE_INFO{
    .dynamicStateCount = static_cast<u32>(DYNAMIC_STATES.size()),
    .pDynamicStates = DYNAMIC_STATES.data(),
};

constexpr vk::PipelineColorBlendAttachmentState COLOR_BLEND_ATTACHMENT{
    .blendEnable = VK_FALSE,
    .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                      vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
};

constexpr vk::PipelineColorBlendStateCreateInfo PIPELINE_COLOR_BLEND_STATE_CREATE_INFO{
    .logicOpEnable = VK_FALSE,
    .attachmentCount = 1,
    .pAttachments = &COLOR_BLEND_ATTACHMENT,
};
constexpr vk::PipelineDepthStencilStateCreateInfo PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO{
    .depthTestEnable = VK_TRUE,
    .depthWriteEnable = VK_TRUE,
    .depthCompareOp = vk::CompareOp::eAlways,
    .depthBoundsTestEnable = VK_FALSE,
    .stencilTestEnable = VK_FALSE,
    .front = vk::StencilOpState{},
    .back = vk::StencilOpState{},
    .minDepthBounds = 0.0f,
    .maxDepthBounds = 0.0f,
};

template <vk::Filter filter>
inline constexpr vk::SamplerCreateInfo SAMPLER_CREATE_INFO{
    .magFilter = filter,
    .minFilter = filter,
    .mipmapMode = vk::SamplerMipmapMode::eNearest,
    .addressModeU = vk::SamplerAddressMode::eClampToEdge,
    .addressModeV = vk::SamplerAddressMode::eClampToEdge,
    .addressModeW = vk::SamplerAddressMode::eClampToEdge,
    .mipLodBias = 0.0f,
    .anisotropyEnable = VK_FALSE,
    .maxAnisotropy = 0.0f,
    .compareEnable = VK_FALSE,
    .compareOp = vk::CompareOp::eNever,
    .minLod = 0.0f,
    .maxLod = 0.0f,
    .borderColor = vk::BorderColor::eFloatOpaqueWhite,
    .unnormalizedCoordinates = VK_FALSE,
};

constexpr vk::PipelineLayoutCreateInfo PipelineLayoutCreateInfo(
    const vk::DescriptorSetLayout* set_layout, bool compute = false, bool filter = false) {
    return vk::PipelineLayoutCreateInfo{
        .setLayoutCount = 1,
        .pSetLayouts = set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges =
            (compute ? &COMPUTE_PUSH_CONSTANT_RANGE
                     : (filter ? &FILTER_PUSH_CONSTANT_RANGE : &PUSH_CONSTANT_RANGE)),
    };
}

constexpr std::array<vk::PipelineShaderStageCreateInfo, 2> MakeStages(
    vk::ShaderModule vertex_shader, vk::ShaderModule fragment_shader) {
    return std::array{
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = vertex_shader,
            .pName = "main",
        },
        vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = fragment_shader,
            .pName = "main",
        },
    };
}

constexpr vk::PipelineShaderStageCreateInfo MakeStages(vk::ShaderModule compute_shader) {
    return vk::PipelineShaderStageCreateInfo{
        .stage = vk::ShaderStageFlagBits::eCompute,
        .module = compute_shader,
        .pName = "main",
    };
}

constexpr vk::Format ANIME4K_XY_FORMAT = vk::Format::eR16G16Sfloat;
constexpr vk::Format ANIME4K_LUMAD_FORMAT = vk::Format::eR16Sfloat;

constexpr u32 ANIME4K_INTERNAL_SCALE = 2;

constexpr std::size_t ANIME4K_MAX_CACHED_IMAGES = 4;

constexpr vk::MemoryBarrier FILTER_PASS_BARRIER{
    .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
    .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eColorAttachmentRead |
                     vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eTransferRead |
                     vk::AccessFlagBits::eTransferWrite,
};
constexpr vk::PipelineStageFlags FILTER_PASS_SRC_STAGES =
    vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader;
constexpr vk::PipelineStageFlags FILTER_PASS_DST_STAGES =
    vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader |
    vk::PipelineStageFlagBits::eTransfer;

vk::RenderPass CreateColorRenderPass(vk::Device device, vk::Format format) {
    const vk::AttachmentDescription attachment = {
        .format = format,
        .samples = vk::SampleCountFlagBits::e1,
        .loadOp = vk::AttachmentLoadOp::eDontCare,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .stencilLoadOp = vk::AttachmentLoadOp::eDontCare,
        .stencilStoreOp = vk::AttachmentStoreOp::eDontCare,
        .initialLayout = vk::ImageLayout::eGeneral,
        .finalLayout = vk::ImageLayout::eGeneral,
    };
    const vk::AttachmentReference color_attachment_ref = {
        .attachment = 0,
        .layout = vk::ImageLayout::eGeneral,
    };
    const vk::SubpassDescription subpass = {
        .pipelineBindPoint = vk::PipelineBindPoint::eGraphics,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_attachment_ref,
    };
    return device.createRenderPass({
        .attachmentCount = 1,
        .pAttachments = &attachment,
        .subpassCount = 1,
        .pSubpasses = &subpass,
    });
}

/// Grows rect by margin on every side, clamped to an image of the given extent
Common::Rectangle<u32> ExpandRect(Common::Rectangle<u32> rect, u32 margin,
                                  const VideoCore::Extent& extent) {
    const u32 left = std::min(rect.left, rect.right);
    const u32 right = std::max(rect.left, rect.right);
    const u32 bottom = std::min(rect.bottom, rect.top);
    const u32 top = std::max(rect.bottom, rect.top);
    return Common::Rectangle<u32>{
        left > margin ? left - margin : 0,
        std::min(top + margin, extent.height),
        std::min(right + margin, extent.width),
        bottom > margin ? bottom - margin : 0,
    };
}

} // Anonymous namespace

struct BlitHelper::Anime4KImages {
    explicit Anime4KImages(const Instance& instance) : xy{instance}, lumad{instance} {}

    Handle xy;
    Handle lumad;
    u64 tick{};
};

BlitHelper::BlitHelper(const Instance& instance_, Scheduler& scheduler_,
                       RenderManager& renderpass_cache_, DescriptorUpdateQueue& update_queue_)
    : instance{instance_}, scheduler{scheduler_}, renderpass_cache{renderpass_cache_},
      update_queue{update_queue_}, device{instance.GetDevice()},
      compute_provider{instance, scheduler.GetMasterSemaphore(), COMPUTE_BINDINGS},
      compute_buffer_provider{instance, scheduler.GetMasterSemaphore(), COMPUTE_BUFFER_BINDINGS},
      two_textures_provider{instance, scheduler.GetMasterSemaphore(), TWO_TEXTURES_BINDINGS, 16},
      single_texture_provider{instance, scheduler.GetMasterSemaphore(), SINGLE_TEXTURE_BINDINGS,
                              16},
      three_textures_provider{instance, scheduler.GetMasterSemaphore(), THREE_TEXTURES_BINDINGS,
                              16},
      compute_pipeline_layout{
          device.createPipelineLayout(PipelineLayoutCreateInfo(&compute_provider.Layout(), true))},
      compute_buffer_pipeline_layout{device.createPipelineLayout(
          PipelineLayoutCreateInfo(&compute_buffer_provider.Layout(), true))},
      two_textures_pipeline_layout{
          device.createPipelineLayout(PipelineLayoutCreateInfo(&two_textures_provider.Layout()))},
      single_texture_pipeline_layout{device.createPipelineLayout(
          PipelineLayoutCreateInfo(&single_texture_provider.Layout(), false, true))},
      three_textures_pipeline_layout{device.createPipelineLayout(
          PipelineLayoutCreateInfo(&three_textures_provider.Layout(), false, true))},
      full_screen_vert{Compile(HostShaders::FULL_SCREEN_TRIANGLE_VERT,
                               vk::ShaderStageFlagBits::eVertex, device)},
      pass_through_frag{
          Compile(HostShaders::PASS_THROUGH_FRAG, vk::ShaderStageFlagBits::eFragment, device)},
      d24s8_to_rgba8_comp{Compile(HostShaders::VULKAN_D24S8_TO_RGBA8_COMP,
                                  vk::ShaderStageFlagBits::eCompute, device)},
      d24s8_to_rgba8_ms_comp{instance_.IsMultiSampleSupported()
                                 ? Compile(HostShaders::VULKAN_D24S8_TO_RGBA8_MS_COMP,
                                           vk::ShaderStageFlagBits::eCompute, device)
                                 : VK_NULL_HANDLE},
      depth_to_buffer_comp{Compile(HostShaders::VULKAN_DEPTH_TO_BUFFER_COMP,
                                   vk::ShaderStageFlagBits::eCompute, device)},
      blit_depth_stencil_frag{VK_NULL_HANDLE},
      // Texture filtering shader modules
      bicubic_frag{Compile(HostShaders::BICUBIC_FRAG, vk::ShaderStageFlagBits::eFragment, device)},
      scale_force_frag{
          Compile(HostShaders::SCALE_FORCE_FRAG, vk::ShaderStageFlagBits::eFragment, device)},
      xbrz_frag{
          Compile(HostShaders::XBRZ_FREESCALE_FRAG, vk::ShaderStageFlagBits::eFragment, device)},
      mmpx_frag{Compile(HostShaders::MMPX_FRAG, vk::ShaderStageFlagBits::eFragment, device)},
      refine_frag{Compile(HostShaders::REFINE_FRAG, vk::ShaderStageFlagBits::eFragment, device)},
      x_gradient_frag{
          Compile(HostShaders::X_GRADIENT_FRAG, vk::ShaderStageFlagBits::eFragment, device)},
      y_gradient_frag{
          Compile(HostShaders::Y_GRADIENT_FRAG, vk::ShaderStageFlagBits::eFragment, device)},
      xy_renderpass{CreateColorRenderPass(device, ANIME4K_XY_FORMAT)},
      lumad_renderpass{CreateColorRenderPass(device, ANIME4K_LUMAD_FORMAT)},
      d24s8_to_rgba8_pipeline{MakeComputePipeline(d24s8_to_rgba8_comp, compute_pipeline_layout)},
      d24s8_to_rgba8_ms_pipeline{
          instance_.IsMultiSampleSupported()
              ? MakeComputePipeline(d24s8_to_rgba8_ms_comp, compute_pipeline_layout)
              : VK_NULL_HANDLE},
      depth_to_buffer_pipeline{
          MakeComputePipeline(depth_to_buffer_comp, compute_buffer_pipeline_layout)},
      linear_sampler{device.createSampler(SAMPLER_CREATE_INFO<vk::Filter::eLinear>)},
      nearest_sampler{device.createSampler(SAMPLER_CREATE_INFO<vk::Filter::eNearest>)} {

    if (instance.IsShaderStencilExportSupported()) {
        blit_depth_stencil_frag = Compile(HostShaders::VULKAN_BLIT_DEPTH_STENCIL_FRAG,
                                          vk::ShaderStageFlagBits::eFragment, device);
        // Create just the first one, the rest will be created on demand when needed
        MakeDepthStencilBlitPipeline(vk::SampleCountFlagBits::e1);
    }

    for (std::size_t src = 0; src < COLOR16_FORMATS.size(); src++) {
        for (std::size_t dst = 0; dst < COLOR16_FORMATS.size(); dst++) {
            if (src == dst) {
                continue;
            }
            const std::string defines =
                fmt::format("#define SRC_FORMAT {}\n#define DST_FORMAT {}\n",
                            VideoCore::PixelFormatAsString(COLOR16_FORMATS[src]),
                            VideoCore::PixelFormatAsString(COLOR16_FORMATS[dst]));
            color16_reinterpret_frag[src][dst] =
                Compile(HostShaders::COLOR16_REINTERPRET_FRAG, vk::ShaderStageFlagBits::eFragment,
                        device, defines);
        }
    }

    if (instance.HasDebuggingToolAttached()) {
        SetObjectName(device, compute_pipeline_layout, "BlitHelper: compute_pipeline_layout");
        SetObjectName(device, compute_buffer_pipeline_layout,
                      "BlitHelper: compute_buffer_pipeline_layout");
        SetObjectName(device, two_textures_pipeline_layout,
                      "BlitHelper: two_textures_pipeline_layout");
        SetObjectName(device, single_texture_pipeline_layout,
                      "BlitHelper: single_texture_pipeline_layout");
        SetObjectName(device, three_textures_pipeline_layout,
                      "BlitHelper: three_textures_pipeline_layout");
        SetObjectName(device, full_screen_vert, "BlitHelper: full_screen_vert");
        SetObjectName(device, d24s8_to_rgba8_comp, "BlitHelper: d24s8_to_rgba8_comp");
        if (d24s8_to_rgba8_ms_comp) {
            SetObjectName(device, d24s8_to_rgba8_ms_comp, "BlitHelper: d24s8_to_rgba8_ms_comp");
        }
        SetObjectName(device, depth_to_buffer_comp, "BlitHelper: depth_to_buffer_comp");
        if (blit_depth_stencil_frag) {
            SetObjectName(device, blit_depth_stencil_frag, "BlitHelper: blit_depth_stencil_frag");
        }
        SetObjectName(device, d24s8_to_rgba8_pipeline, "BlitHelper: d24s8_to_rgba8_pipeline");
        if (d24s8_to_rgba8_ms_pipeline) {
            SetObjectName(device, d24s8_to_rgba8_ms_pipeline,
                          "BlitHelper: d24s8_to_rgba8_ms_pipeline");
        }
        SetObjectName(device, depth_to_buffer_pipeline, "BlitHelper: depth_to_buffer_pipeline");
        SetObjectName(device, linear_sampler, "BlitHelper: linear_sampler");
        SetObjectName(device, nearest_sampler, "BlitHelper: nearest_sampler");
    }
}

BlitHelper::~BlitHelper() {
    for (const auto& [_, pipeline] : filter_pipeline_cache) {
        device.destroyPipeline(pipeline);
    }
    filter_pipeline_cache.clear();
    device.destroyPipelineLayout(compute_pipeline_layout);
    device.destroyPipelineLayout(compute_buffer_pipeline_layout);
    device.destroyPipelineLayout(two_textures_pipeline_layout);
    device.destroyPipelineLayout(single_texture_pipeline_layout);
    device.destroyPipelineLayout(three_textures_pipeline_layout);
    device.destroyShaderModule(full_screen_vert);
    device.destroyShaderModule(d24s8_to_rgba8_comp);
    if (d24s8_to_rgba8_ms_comp) {
        device.destroyShaderModule(d24s8_to_rgba8_ms_comp);
    }
    device.destroyShaderModule(depth_to_buffer_comp);
    if (blit_depth_stencil_frag) {
        device.destroyShaderModule(blit_depth_stencil_frag);
    }
    // Destroy texture filtering shader modules
    device.destroyShaderModule(bicubic_frag);
    device.destroyShaderModule(pass_through_frag);
    device.destroyShaderModule(scale_force_frag);
    device.destroyShaderModule(xbrz_frag);
    device.destroyShaderModule(mmpx_frag);
    device.destroyShaderModule(refine_frag);
    device.destroyShaderModule(x_gradient_frag);
    device.destroyShaderModule(y_gradient_frag);
    for (const auto& modules : color16_reinterpret_frag) {
        for (const vk::ShaderModule module : modules) {
            if (module) {
                device.destroyShaderModule(module);
            }
        }
    }
    device.destroyRenderPass(xy_renderpass);
    device.destroyRenderPass(lumad_renderpass);
    device.destroyPipeline(depth_to_buffer_pipeline);
    device.destroyPipeline(d24s8_to_rgba8_pipeline);
    if (d24s8_to_rgba8_ms_pipeline) {
        device.destroyPipeline(d24s8_to_rgba8_ms_pipeline);
    }
    for (const vk::Pipeline& pipeline : depth_blit_pipeline) {
        if (pipeline) {
            device.destroyPipeline(pipeline);
        }
    }
    device.destroySampler(linear_sampler);
    device.destroySampler(nearest_sampler);
}

void BindBlitState(vk::CommandBuffer cmdbuf, vk::PipelineLayout layout,
                   const VideoCore::TextureBlit& blit, const Surface& dest) {
    const vk::Offset2D offset{
        .x = std::min<s32>(blit.dst_rect.left, blit.dst_rect.right),
        .y = std::min<s32>(blit.dst_rect.bottom, blit.dst_rect.top),
    };
    const vk::Extent2D extent{
        .width = blit.dst_rect.GetWidth(),
        .height = blit.dst_rect.GetHeight(),
    };
    const vk::Viewport viewport{
        .x = static_cast<float>(offset.x),
        .y = static_cast<float>(offset.y),
        .width = static_cast<float>(extent.width),
        .height = static_cast<float>(extent.height),
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };
    const vk::Rect2D scissor{
        .offset = offset,
        .extent = extent,
    };
    const float scale_x = static_cast<float>(blit.src_rect.GetWidth());
    const float scale_y = static_cast<float>(blit.src_rect.GetHeight());
    const PushConstants push_constants{
        .tex_scale = {scale_x, scale_y},
        .tex_offset = {static_cast<float>(blit.src_rect.left),
                       static_cast<float>(blit.src_rect.bottom)},
    };
    cmdbuf.setViewport(0, viewport);
    cmdbuf.setScissor(0, scissor);
    cmdbuf.pushConstants(layout,
                         vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0,
                         sizeof(push_constants), &push_constants);
}

bool BlitHelper::BlitDepthStencil(Surface& source, Surface& dest,
                                  const VideoCore::TextureBlit& blit) {
    if (!instance.IsShaderStencilExportSupported()) {
        LOG_ERROR(Render_Vulkan, "Unable to emulate depth stencil images");
        return false;
    }

    const vk::Rect2D dst_render_area = {
        .offset = {0, 0},
        .extent = {dest.GetScaledWidth(), dest.GetScaledHeight()},
    };

    const auto descriptor_set = two_textures_provider.Commit();
    update_queue.AddImageSampler(descriptor_set, 0, 0, source.DepthView(), nearest_sampler);
    update_queue.AddImageSampler(descriptor_set, 1, 0, source.StencilView(), nearest_sampler);

    const RenderPass depth_pass = {
        .framebuffer = dest.Framebuffer(),
        .render_pass =
            renderpass_cache.GetRenderpass(PixelFormat::Invalid, dest.pixel_format, false),
        .render_area = dst_render_area,
    };
    renderpass_cache.BeginRendering(depth_pass);

    scheduler.Record([blit, descriptor_set, &dest, this](vk::CommandBuffer cmdbuf) {
        const vk::PipelineLayout layout = two_textures_pipeline_layout;

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics,
                            MakeDepthStencilBlitPipeline(vk::SampleCountFlagBits::e1));
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0, descriptor_set, {});
        BindBlitState(cmdbuf, layout, blit, dest);
        cmdbuf.draw(3, 1, 0, 0);
    });
    scheduler.MakeDirty(StateFlags::Pipeline);
    return true;
}

bool BlitHelper::ConvertDS24S8ToRGBA8(Surface& source, Surface& dest,
                                      const VideoCore::TextureCopy& copy) {

    const bool multisample = (source.sample_count > 1) && (dest.sample_count > 1);
    const Type src_type = multisample ? Type::MultiSampled : Type::Current;

    if (multisample && !instance.IsMultiSampleSupported()) {
        LOG_ERROR(Render_Vulkan,
                  "Multisampled DS24S8->RGBA8 conversion is not supported on this device");
        return false;
    }
    const auto pipeline = multisample ? d24s8_to_rgba8_ms_pipeline : d24s8_to_rgba8_pipeline;

    const auto descriptor_set = compute_provider.Commit();
    update_queue.AddImageSampler(descriptor_set, 0, 0, source.ImageView(ViewType::Depth, src_type),
                                 VK_NULL_HANDLE, vk::ImageLayout::eDepthStencilReadOnlyOptimal);
    update_queue.AddImageSampler(descriptor_set, 1, 0,
                                 source.ImageView(ViewType::Stencil, src_type), VK_NULL_HANDLE,
                                 vk::ImageLayout::eDepthStencilReadOnlyOptimal);
    update_queue.AddStorageImage(descriptor_set, 2, dest.ImageView(ViewType::Sample, src_type));

    renderpass_cache.EndRendering();

    scheduler.Record([this, pipeline, descriptor_set, copy, src_image = source.Image(src_type),
                      dst_image = dest.Image(src_type)](vk::CommandBuffer cmdbuf) {
        const std::array pre_barriers = {
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eDepthStencilAttachmentWrite,
                .dstAccessMask = vk::AccessFlagBits::eShaderRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange{
                    .aspectMask =
                        vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eShaderWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
        };
        const std::array post_barriers = {
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eShaderRead,
                .dstAccessMask = vk::AccessFlagBits::eDepthStencilAttachmentWrite |
                                 vk::AccessFlagBits::eDepthStencilAttachmentRead,
                .oldLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = src_image,
                .subresourceRange{
                    .aspectMask =
                        vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eShaderWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dst_image,
                .subresourceRange{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = VK_REMAINING_MIP_LEVELS,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            }};
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits::eLateFragmentTests,
                               vk::PipelineStageFlagBits::eComputeShader,
                               vk::DependencyFlagBits::eByRegion, {}, {}, pre_barriers);

        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, compute_pipeline_layout, 0,
                                  descriptor_set, {});
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);

        const ComputeInfo info = {
            .src_offset = Common::Vec2i{static_cast<int>(copy.src_offset.x),
                                        static_cast<int>(copy.src_offset.y)},
            .dst_offset = Common::Vec2i{static_cast<int>(copy.dst_offset.x),
                                        static_cast<int>(copy.dst_offset.y)},
        };
        cmdbuf.pushConstants(compute_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(info), &info);

        cmdbuf.dispatch(copy.extent.width / 8, copy.extent.height / 8, 1);

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                               vk::PipelineStageFlagBits::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits::eLateFragmentTests |
                                   vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
    });

    if (multisample) {
        // Resolve the destination image if needed
        ResolveTexture(dest);
    }
    return true;
}

bool BlitHelper::ReinterpretColor16(Surface& source, Surface& dest,
                                    const VideoCore::TextureCopy& copy) {
    const auto src_index = Color16Index(source.pixel_format);
    const auto dst_index = Color16Index(dest.pixel_format);
    if (!src_index || !dst_index || copy.src_level != 0 || copy.dst_level != 0 ||
        source.sample_count > 1 || dest.sample_count > 1) {
        return false;
    }

    const auto descriptor_set = single_texture_provider.Commit();
    update_queue.AddImageSampler(descriptor_set, 0, 0, source.ImageView(), nearest_sampler,
                                 vk::ImageLayout::eGeneral);

    const auto renderpass =
        renderpass_cache.GetRenderpass(dest.pixel_format, PixelFormat::Invalid, false);
    const vk::Pipeline pipeline =
        MakeFilterPipeline(color16_reinterpret_frag[*src_index][*dst_index],
                           single_texture_pipeline_layout, renderpass);

    renderpass_cache.EndRendering();
    const auto color_barrier = [](vk::Image image, vk::AccessFlags src_access,
                                  vk::AccessFlags dst_access) {
        return vk::ImageMemoryBarrier{
            .srcAccessMask = src_access,
            .dstAccessMask = dst_access,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange{
                .aspectMask = vk::ImageAspectFlagBits::eColor,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
    };
    constexpr vk::AccessFlags write_access =
        vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eTransferWrite;
    constexpr vk::AccessFlags attachment_access =
        vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eColorAttachmentRead;
    constexpr vk::PipelineStageFlags write_stages =
        vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eTransfer |
        vk::PipelineStageFlagBits::eFragmentShader;
    const std::array pre_barriers = {
        color_barrier(source.Image(), write_access, vk::AccessFlagBits::eShaderRead),
        color_barrier(dest.Image(), write_access | vk::AccessFlagBits::eShaderRead,
                      attachment_access),
    };
    const auto post_barrier = color_barrier(
        dest.Image(), vk::AccessFlagBits::eColorAttachmentWrite,
        vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead | attachment_access);
    scheduler.Record([pre_barriers, write_stages](vk::CommandBuffer cmdbuf) {
        cmdbuf.pipelineBarrier(write_stages,
                               vk::PipelineStageFlagBits::eFragmentShader |
                                   vk::PipelineStageFlagBits::eColorAttachmentOutput,
                               vk::DependencyFlagBits::eByRegion, {}, {}, pre_barriers);
    });

    const Common::Rectangle<u32> src_rect{copy.src_offset.x, copy.src_offset.y + copy.extent.height,
                                          copy.src_offset.x + copy.extent.width, copy.src_offset.y};
    const Common::Rectangle<u32> dst_rect{copy.dst_offset.x, copy.dst_offset.y + copy.extent.height,
                                          copy.dst_offset.x + copy.extent.width, copy.dst_offset.y};
    DrawFilter(pipeline, single_texture_pipeline_layout, descriptor_set, dest.Framebuffer(),
               renderpass, dst_rect, src_rect, source.RealExtent(), 1.0f);
    renderpass_cache.EndRendering();
    scheduler.Record([post_barrier, write_stages](vk::CommandBuffer cmdbuf) {
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, write_stages,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barrier);
    });
    return true;
}

bool BlitHelper::DepthToBuffer(Surface& source, vk::Buffer buffer,
                               const VideoCore::BufferTextureCopy& copy) {
    const auto descriptor_set = compute_buffer_provider.Commit();
    update_queue.AddImageSampler(descriptor_set, 0, 0, source.DepthView(), nearest_sampler,
                                 vk::ImageLayout::eDepthStencilReadOnlyOptimal);
    update_queue.AddImageSampler(descriptor_set, 1, 0, source.StencilView(), nearest_sampler,
                                 vk::ImageLayout::eDepthStencilReadOnlyOptimal);
    update_queue.AddBuffer(descriptor_set, 2, buffer, copy.buffer_offset, copy.buffer_size,
                           vk::DescriptorType::eStorageBuffer);

    renderpass_cache.EndRendering();
    scheduler.Record([this, descriptor_set, copy, src_image = source.Image(),
                      extent = source.RealExtent(false)](vk::CommandBuffer cmdbuf) {
        const vk::ImageMemoryBarrier pre_barrier = {
            .srcAccessMask = vk::AccessFlagBits::eDepthStencilAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src_image,
            .subresourceRange{
                .aspectMask = vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        const vk::ImageMemoryBarrier post_barrier = {
            .srcAccessMask = vk::AccessFlagBits::eShaderRead,
            .dstAccessMask = vk::AccessFlagBits::eDepthStencilAttachmentWrite |
                             vk::AccessFlagBits::eDepthStencilAttachmentRead,
            .oldLayout = vk::ImageLayout::eDepthStencilReadOnlyOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = src_image,
            .subresourceRange{
                .aspectMask = vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil,
                .baseMipLevel = 0,
                .levelCount = VK_REMAINING_MIP_LEVELS,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits::eLateFragmentTests,
                               vk::PipelineStageFlagBits::eComputeShader,
                               vk::DependencyFlagBits::eByRegion, {}, {}, pre_barrier);

        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eCompute, compute_buffer_pipeline_layout,
                                  0, descriptor_set, {});
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, depth_to_buffer_pipeline);

        const ComputeInfo info = {
            .src_offset = Common::Vec2i{static_cast<int>(copy.texture_rect.left),
                                        static_cast<int>(copy.texture_rect.bottom)},
            .src_extent =
                Common::Vec2i{static_cast<int>(extent.width), static_cast<int>(extent.height)},
        };
        cmdbuf.pushConstants(compute_buffer_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                             sizeof(ComputeInfo), &info);

        cmdbuf.dispatch(copy.texture_rect.GetWidth() / 8, copy.texture_rect.GetHeight() / 8, 1);

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                               vk::PipelineStageFlagBits::eEarlyFragmentTests |
                                   vk::PipelineStageFlagBits::eLateFragmentTests |
                                   vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, {}, {}, post_barrier);
    });
    return true;
}

void BlitHelper::ResolveTexture(Surface& surface) {
    scheduler.Record([width = surface.GetScaledWidth(), height = surface.GetScaledHeight(),
                      aspect = surface.Aspect(), access_flags = surface.AccessFlags(),
                      pipeline_state_flags = surface.PipelineStageFlags(),
                      msaa_image = surface.Image(Type::MultiSampled),
                      dest_image = surface.Image()](vk::CommandBuffer cmdbuf) {
        const vk::ImageResolve resolve_area = {
            .srcSubresource{
                .aspectMask = aspect,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .srcOffset = {},
            .dstSubresource{
                .aspectMask = aspect,
                .mipLevel = 0,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
            .dstOffset = {},
            .extent{
                .width = width,
                .height = height,
                .depth = 1,
            },
        };

        const vk::ImageSubresourceRange subresource_range = vk::ImageSubresourceRange{
            .aspectMask = aspect,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = VK_REMAINING_ARRAY_LAYERS,
        };

        const std::array read_barriers = {
            vk::ImageMemoryBarrier{
                .srcAccessMask = access_flags,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferSrcOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = msaa_image,
                .subresourceRange = subresource_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = access_flags,
                .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dest_image,
                .subresourceRange = subresource_range,
            },
        };
        const std::array write_barriers = {
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferRead,
                .dstAccessMask = access_flags,
                .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = msaa_image,
                .subresourceRange = subresource_range,
            },
            vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                .dstAccessMask = access_flags,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = dest_image,
                .subresourceRange = subresource_range,
            },
        };

        cmdbuf.pipelineBarrier(pipeline_state_flags, vk::PipelineStageFlagBits::eTransfer,
                               vk::DependencyFlagBits::eByRegion, {}, {}, read_barriers);

        cmdbuf.resolveImage(msaa_image, vk::ImageLayout::eTransferSrcOptimal, dest_image,
                            vk::ImageLayout::eTransferDstOptimal, resolve_area);

        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, pipeline_state_flags,
                               vk::DependencyFlagBits::eByRegion, {}, {}, write_barriers);
    });
}

void BlitHelper::BlitMultisample(Surface& surface, const VideoCore::TextureBlit& blit) {
    if (surface.sample_count == 1) {
        LOG_ERROR(Render_Vulkan, "Unable to do a multisample blit on a non-multisample surface");
        return;
    }

    const bool is_depth_stencil = surface.type == VideoCore::SurfaceType::Depth ||
                                  surface.type == VideoCore::SurfaceType::DepthStencil;
    if (is_depth_stencil) {
        if (!instance.IsShaderStencilExportSupported()) {
            LOG_ERROR(Render_Vulkan, "Unable to emulate depth stencil images");
            return;
        }

        const vk::Rect2D dst_render_area = {
            .offset = {0, 0},
            .extent = {surface.GetScaledWidth(), surface.GetScaledHeight()},
        };

        const vk::DescriptorSet descriptor_set = two_textures_provider.Commit();
        update_queue.AddImageSampler(descriptor_set, 0, 0, surface.DepthView(), nearest_sampler);
        update_queue.AddImageSampler(descriptor_set, 1, 0, surface.StencilView(), nearest_sampler);

        const RenderPass depth_pass = {
            .framebuffer = surface.Framebuffer(Type::MultiSampled),
            .render_pass = renderpass_cache.GetRenderpass(
                PixelFormat::Invalid, surface.pixel_format, false, surface.sample_count),
            .render_area = dst_render_area,
        };
        renderpass_cache.BeginRendering(depth_pass);

        const vk::Pipeline depth_blit_pipeline = MakeDepthStencilBlitPipeline(
            static_cast<vk::SampleCountFlagBits>(surface.sample_count));

        scheduler.Record(
            [blit, descriptor_set, &surface, depth_blit_pipeline, this](vk::CommandBuffer cmdbuf) {
                const vk::PipelineLayout layout = two_textures_pipeline_layout;

                cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, depth_blit_pipeline);
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0,
                                          descriptor_set, {});
                BindBlitState(cmdbuf, layout, blit, surface);
                cmdbuf.draw(3, 1, 0, 0);
            });
        scheduler.MakeDirty(StateFlags::Pipeline);
        return;
    }

    const vk::Pipeline pipeline =
        MakeFilterPipeline(pass_through_frag, single_texture_pipeline_layout, surface.pixel_format,
                           surface.sample_count);
    const vk::PipelineLayout layout = single_texture_pipeline_layout;
    const vk::DescriptorSet texture_descriptor_set = single_texture_provider.Commit();
    update_queue.AddImageSampler(texture_descriptor_set, 0, 0, surface.ImageView(ViewType::Sample),
                                 nearest_sampler, vk::ImageLayout::eGeneral);
    const vk::RenderPass renderpass = renderpass_cache.GetRenderpass(
        surface.pixel_format, VideoCore::PixelFormat::Invalid, false, surface.sample_count);

    // Blit into the MSAA texture using a render-pass
    const RenderPass render_pass = {
        .framebuffer = surface.Framebuffer(Type::MultiSampled),
        .render_pass = renderpass,
        .render_area =
            {
                .offset = {0, 0},
                .extent = {surface.GetScaledWidth(), surface.GetScaledHeight()},
            },
    };

    renderpass_cache.BeginRendering(render_pass);
    const float src_scale = static_cast<float>(surface.GetResScale());
    // Calculate normalized texture coordinates like OpenGL does
    const auto src_extent = surface.RealExtent(false); // Get unscaled texture extent
    const float tex_scale_x =
        static_cast<float>(blit.src_rect.GetWidth()) / static_cast<float>(src_extent.width);
    const float tex_scale_y =
        static_cast<float>(blit.src_rect.GetHeight()) / static_cast<float>(src_extent.height);
    const float tex_offset_x =
        static_cast<float>(blit.src_rect.left) / static_cast<float>(src_extent.width);
    const float tex_offset_y =
        static_cast<float>(blit.src_rect.bottom) / static_cast<float>(src_extent.height);

    scheduler.Record([pipeline, layout, texture_descriptor_set, blit, tex_scale_x, tex_scale_y,
                      tex_offset_x, tex_offset_y, src_scale](vk::CommandBuffer cmdbuf) {
        const FilterPushConstants push_constants{
            .tex_scale = {tex_scale_x, tex_scale_y},
            .tex_offset = {tex_offset_x, tex_offset_y},
            .res_scale = src_scale,
        };

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);

        // Bind single texture descriptor set
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0,
                                  texture_descriptor_set, {});

        cmdbuf.pushConstants(layout, FILTER_PUSH_CONSTANT_RANGE.stageFlags,
                             FILTER_PUSH_CONSTANT_RANGE.offset, FILTER_PUSH_CONSTANT_RANGE.size,
                             &push_constants);

        // Set up viewport and scissor for filtering (don't use BindBlitState as it overwrites
        // push constants)
        const vk::Offset2D offset{
            .x = std::min<s32>(blit.dst_rect.left, blit.dst_rect.right),
            .y = std::min<s32>(blit.dst_rect.bottom, blit.dst_rect.top),
        };
        const vk::Extent2D extent{
            .width = blit.dst_rect.GetWidth(),
            .height = blit.dst_rect.GetHeight(),
        };
        const vk::Viewport viewport{
            .x = static_cast<float>(offset.x),
            .y = static_cast<float>(offset.y),
            .width = static_cast<float>(extent.width),
            .height = static_cast<float>(extent.height),
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        const vk::Rect2D scissor{
            .offset = offset,
            .extent = extent,
        };
        cmdbuf.setViewport(0, viewport);
        cmdbuf.setScissor(0, scissor);
        cmdbuf.draw(3, 1, 0, 0);
    });
    scheduler.MakeDirty(StateFlags::Pipeline);
}

vk::Pipeline BlitHelper::MakeComputePipeline(vk::ShaderModule shader, vk::PipelineLayout layout) {
    const vk::ComputePipelineCreateInfo compute_info = {
        .stage = MakeStages(shader),
        .layout = layout,
    };

    if (const auto result = device.createComputePipeline({}, compute_info);
        result.result == vk::Result::eSuccess) {
        return result.value;
    } else {
        LOG_CRITICAL(Render_Vulkan, "Compute pipeline creation failed!");
        UNREACHABLE();
    }
}

vk::Pipeline BlitHelper::MakeDepthStencilBlitPipeline(vk::SampleCountFlagBits sample_count) {

    if (!instance.IsShaderStencilExportSupported()) {
        LOG_ERROR(Render_Vulkan, "Unable to create depth stencil blit pipeline");
        return VK_NULL_HANDLE;
    }
    const std::array stages = MakeStages(full_screen_vert, blit_depth_stencil_frag);
    const auto renderpass = renderpass_cache.GetRenderpass(VideoCore::PixelFormat::Invalid,
                                                           VideoCore::PixelFormat::D24S8, false,
                                                           static_cast<u8>(sample_count));

    const u32 sample_index = static_cast<u32>(std::bit_width(static_cast<u32>(sample_count)) - 1);

    if (depth_blit_pipeline[sample_index]) {
        return depth_blit_pipeline[sample_index];
    }

    const vk::GraphicsPipelineCreateInfo depth_stencil_info = {
        .stageCount = static_cast<u32>(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pInputAssemblyState = &PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .pTessellationState = nullptr,
        .pViewportState = &PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .pRasterizationState = &PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .pMultisampleState = &PIPELINE_MULTISAMPLE_STATE_CREATE_INFOS.at(sample_index),
        .pDepthStencilState = &PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .pColorBlendState = &PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .pDynamicState = &PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .layout = two_textures_pipeline_layout,
        .renderPass = renderpass,
    };

    if (const auto result = device.createGraphicsPipeline({}, depth_stencil_info);
        result.result == vk::Result::eSuccess) {
        if (instance.HasDebuggingToolAttached()) {
            SetObjectName(device, result.value, "BlitHelper: depth_blit_pipeline samples:{}",
                          static_cast<u32>(sample_count));
        }
        depth_blit_pipeline[sample_index] = result.value;
        return result.value;
    } else {
        LOG_CRITICAL(Render_Vulkan, "Depth stencil blit pipeline creation failed!");
        UNREACHABLE();
    }
    return VK_NULL_HANDLE;
}

bool BlitHelper::Filter(Surface& surface, const VideoCore::TextureBlit& blit) {
    const auto filter = Settings::values.texture_filter.GetValue();
    if (filter == Settings::TextureFilter::NoFilter) {
        return false;
    }
    if (blit.src_level != 0) {
        return true;
    }

    switch (filter) {
    case TextureFilter::Anime4K:
        FilterAnime4K(surface, blit);
        break;
    case TextureFilter::Bicubic:
        FilterBicubic(surface, blit);
        break;
    case TextureFilter::ScaleForce:
        FilterScaleForce(surface, blit);
        break;
    case TextureFilter::xBRZ:
        FilterXbrz(surface, blit);
        break;
    case TextureFilter::MMPX:
        FilterMMPX(surface, blit);
        break;
    default:
        LOG_ERROR(Render_Vulkan, "Unknown texture filter {}", filter);
        return false;
    }
    return true;
}

void BlitHelper::FilterAnime4K(Surface& surface, const VideoCore::TextureBlit& blit) {
    // The gradients cover the whole surface so every pass samples its inputs at the same
    // normalized coordinates. Only the region around the blit is drawn.
    const VideoCore::Extent extent = surface.RealExtent(false);
    const VideoCore::Extent temp_extent = {
        .width = extent.width * ANIME4K_INTERNAL_SCALE,
        .height = extent.height * ANIME4K_INTERNAL_SCALE,
    };
    const auto temp_rect = blit.src_rect * ANIME4K_INTERNAL_SCALE;
    // The refine pass reads LUMAD up to two texels around the region, the y gradient pass reads
    // XY one texel around LUMAD.
    const auto lumad_rect = ExpandRect(temp_rect, 2, temp_extent);
    const auto xy_rect = ExpandRect(lumad_rect, 1, temp_extent);

    const Anime4KImages& images = GetAnime4KImages(temp_extent.width, temp_extent.height);
    const vk::ImageView source = surface.ImageView(ViewType::Sample, Type::Base);
    const vk::ImageView xy = images.xy.image_views[ViewType::Sample];
    const vk::ImageView lumad = images.lumad.image_views[ViewType::Sample];
    const vk::PipelineLayout layout = three_textures_pipeline_layout;

    const auto barrier = [this] {
        renderpass_cache.EndRendering();
        scheduler.Record([](vk::CommandBuffer cmdbuf) {
            cmdbuf.pipelineBarrier(FILTER_PASS_SRC_STAGES, FILTER_PASS_DST_STAGES,
                                   vk::DependencyFlagBits::eByRegion, FILTER_PASS_BARRIER, {}, {});
        });
    };

    // An earlier filter may still be reading the intermediate images
    barrier();

    const auto x_set = three_textures_provider.Commit();
    update_queue.AddImageSampler(x_set, 0, 0, source, linear_sampler);
    update_queue.AddImageSampler(x_set, 1, 0, source, linear_sampler);
    update_queue.AddImageSampler(x_set, 2, 0, source, linear_sampler);
    DrawFilter(MakeFilterPipeline(x_gradient_frag, layout, xy_renderpass), layout, x_set,
               images.xy.framebuffer, xy_renderpass, xy_rect, xy_rect, temp_extent, 1.0f);
    barrier();

    const auto y_set = three_textures_provider.Commit();
    update_queue.AddImageSampler(y_set, 0, 0, source, linear_sampler);
    update_queue.AddImageSampler(y_set, 1, 0, source, linear_sampler);
    update_queue.AddImageSampler(y_set, 2, 0, xy, nearest_sampler);
    DrawFilter(MakeFilterPipeline(y_gradient_frag, layout, lumad_renderpass), layout, y_set,
               images.lumad.framebuffer, lumad_renderpass, lumad_rect, lumad_rect, temp_extent,
               1.0f);
    barrier();

    const auto refine_set = three_textures_provider.Commit();
    update_queue.AddImageSampler(refine_set, 0, 0, source, linear_sampler);
    update_queue.AddImageSampler(refine_set, 1, 0, lumad, linear_sampler);
    update_queue.AddImageSampler(refine_set, 2, 0, xy, nearest_sampler);
    const auto renderpass = renderpass_cache.GetRenderpass(surface.pixel_format,
                                                           VideoCore::PixelFormat::Invalid, false);
    DrawFilter(MakeFilterPipeline(refine_frag, layout, renderpass), layout, refine_set,
               surface.Framebuffer(), renderpass, blit.dst_rect, blit.src_rect, extent,
               static_cast<float>(surface.GetResScale()));
    barrier();
}

BlitHelper::Anime4KImages& BlitHelper::GetAnime4KImages(u32 width, u32 height) {
    const u64 tick = scheduler.CurrentTick();
    for (const auto& images : anime4k_images) {
        if (images->xy.width == width && images->xy.height == height) {
            images->tick = tick;
            return *images;
        }
    }

    // Free the least recently used images the GPU is done with
    while (anime4k_images.size() >= ANIME4K_MAX_CACHED_IMAGES) {
        const auto oldest = std::min_element(
            anime4k_images.begin(), anime4k_images.end(),
            [](const auto& lhs, const auto& rhs) { return lhs->tick < rhs->tick; });
        if (!scheduler.IsFree((*oldest)->tick)) {
            break;
        }
        anime4k_images.erase(oldest);
    }

    auto& images = *anime4k_images.emplace_back(std::make_unique<Anime4KImages>(instance));
    images.tick = tick;

    const auto create = [&](Handle& handle, vk::Format format, vk::RenderPass renderpass,
                            std::string_view name) {
        handle.Create(width, height, 1, VideoCore::TextureType::Texture2D, format,
                      vk::SampleCountFlagBits::e1,
                      vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled,
                      {}, vk::ImageAspectFlagBits::eColor, false, name);
        handle.framebuffer = device.createFramebuffer({
            .renderPass = renderpass,
            .attachmentCount = 1,
            .pAttachments = &handle.image_views[ViewType::Sample],
            .width = width,
            .height = height,
            .layers = 1,
        });
    };
    create(images.xy, ANIME4K_XY_FORMAT, xy_renderpass, "Anime4K XY");
    create(images.lumad, ANIME4K_LUMAD_FORMAT, lumad_renderpass, "Anime4K LUMAD");

    renderpass_cache.EndRendering();
    scheduler.Record([xy = images.xy.image, lumad = images.lumad.image](vk::CommandBuffer cmdbuf) {
        const auto init_barrier = [](vk::Image image) {
            return vk::ImageMemoryBarrier{
                .srcAccessMask = vk::AccessFlagBits::eNone,
                .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = image,
                .subresourceRange{
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .baseMipLevel = 0,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = 1,
                },
            };
        };
        const std::array barriers = {init_barrier(xy), init_barrier(lumad)};
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                               vk::PipelineStageFlagBits::eColorAttachmentOutput,
                               vk::DependencyFlagBits::eByRegion, {}, {}, barriers);
    });

    return images;
}

void BlitHelper::FilterBicubic(Surface& surface, const VideoCore::TextureBlit& blit) {
    auto pipeline =
        MakeFilterPipeline(bicubic_frag, single_texture_pipeline_layout, surface.pixel_format);
    FilterPass(surface, pipeline, single_texture_pipeline_layout, blit);
}

void BlitHelper::FilterScaleForce(Surface& surface, const VideoCore::TextureBlit& blit) {
    auto pipeline =
        MakeFilterPipeline(scale_force_frag, single_texture_pipeline_layout, surface.pixel_format);
    FilterPass(surface, pipeline, single_texture_pipeline_layout, blit);
}

void BlitHelper::FilterXbrz(Surface& surface, const VideoCore::TextureBlit& blit) {
    auto pipeline =
        MakeFilterPipeline(xbrz_frag, single_texture_pipeline_layout, surface.pixel_format);
    FilterPass(surface, pipeline, single_texture_pipeline_layout, blit);
}

void BlitHelper::FilterMMPX(Surface& surface, const VideoCore::TextureBlit& blit) {
    auto pipeline =
        MakeFilterPipeline(mmpx_frag, single_texture_pipeline_layout, surface.pixel_format);
    FilterPass(surface, pipeline, single_texture_pipeline_layout, blit);
}

vk::Pipeline BlitHelper::MakeFilterPipeline(vk::ShaderModule fragment_shader,
                                            vk::PipelineLayout layout,
                                            VideoCore::PixelFormat color_format, u8 sample_count) {
    // Use the provided color format for render pass compatibility
    return MakeFilterPipeline(fragment_shader, layout,
                              renderpass_cache.GetRenderpass(color_format,
                                                             VideoCore::PixelFormat::Invalid, false,
                                                             sample_count),
                              sample_count);
}

vk::Pipeline BlitHelper::MakeFilterPipeline(vk::ShaderModule fragment_shader,
                                            vk::PipelineLayout layout, vk::RenderPass renderpass,
                                            u8 sample_count) {
    const VkShaderModule c_shader = static_cast<VkShaderModule>(fragment_shader);
    const VkPipelineLayout c_layout = static_cast<VkPipelineLayout>(layout);
    const VkRenderPass c_renderpass = static_cast<VkRenderPass>(renderpass);
    const u64 cache_key = Common::HashCombine(
        Common::HashCombine(static_cast<u64>(reinterpret_cast<uintptr_t>(c_shader)),
                            static_cast<u64>(reinterpret_cast<uintptr_t>(c_layout))),
        static_cast<u64>(reinterpret_cast<uintptr_t>(c_renderpass)),
        static_cast<u64>(sample_count));

    if (const auto it = filter_pipeline_cache.find(cache_key); it != filter_pipeline_cache.end()) {
        return it->second;
    }

    const std::array stages = MakeStages(full_screen_vert, fragment_shader);

    const u32 sample_index = static_cast<u32>(std::bit_width(static_cast<u32>(sample_count)) - 1);

    const vk::GraphicsPipelineCreateInfo pipeline_info = {
        .stageCount = static_cast<u32>(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pInputAssemblyState = &PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .pTessellationState = nullptr,
        .pViewportState = &PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .pRasterizationState = &PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .pMultisampleState = &PIPELINE_MULTISAMPLE_STATE_CREATE_INFOS.at(sample_index),
        .pDepthStencilState = nullptr,
        .pColorBlendState = &PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .pDynamicState = &PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .layout = layout,
        .renderPass = renderpass,
    };

    if (const auto result = device.createGraphicsPipeline({}, pipeline_info);
        result.result == vk::Result::eSuccess) {
        const vk::Pipeline pipeline = result.value;
        filter_pipeline_cache.emplace(cache_key, pipeline);
        return pipeline;
    } else {
        LOG_CRITICAL(Render_Vulkan, "Filter pipeline creation failed!");
        UNREACHABLE();
    }
}

void BlitHelper::FilterPass(Surface& surface, vk::Pipeline pipeline, vk::PipelineLayout layout,
                            const VideoCore::TextureBlit& blit) {
    const auto texture_descriptor_set = single_texture_provider.Commit();
    update_queue.AddImageSampler(texture_descriptor_set, 0, 0,
                                 surface.ImageView(ViewType::Sample, Type::Base), linear_sampler,
                                 vk::ImageLayout::eGeneral);

    const auto renderpass = renderpass_cache.GetRenderpass(surface.pixel_format,
                                                           VideoCore::PixelFormat::Invalid, false);
    DrawFilter(pipeline, layout, texture_descriptor_set, surface.Framebuffer(), renderpass,
               blit.dst_rect, blit.src_rect, surface.RealExtent(false),
               static_cast<float>(surface.GetResScale()));
}

void BlitHelper::DrawFilter(vk::Pipeline pipeline, vk::PipelineLayout layout,
                            vk::DescriptorSet descriptor_set, vk::Framebuffer framebuffer,
                            vk::RenderPass renderpass, Common::Rectangle<u32> draw_rect,
                            Common::Rectangle<u32> tex_rect, const VideoCore::Extent& tex_extent,
                            float res_scale) {
    const vk::Rect2D area = {
        .offset{
            .x = static_cast<s32>(std::min(draw_rect.left, draw_rect.right)),
            .y = static_cast<s32>(std::min(draw_rect.bottom, draw_rect.top)),
        },
        .extent{
            .width = draw_rect.GetWidth(),
            .height = draw_rect.GetHeight(),
        },
    };
    renderpass_cache.BeginRendering(RenderPass{
        .framebuffer = framebuffer,
        .render_pass = renderpass,
        .render_area = area,
    });

    // Normalized coordinates of tex_rect like OpenGL does
    const FilterPushConstants push_constants{
        .tex_scale = {static_cast<float>(tex_rect.GetWidth()) /
                          static_cast<float>(tex_extent.width),
                      static_cast<float>(tex_rect.GetHeight()) /
                          static_cast<float>(tex_extent.height)},
        .tex_offset = {static_cast<float>(tex_rect.left) / static_cast<float>(tex_extent.width),
                       static_cast<float>(tex_rect.bottom) / static_cast<float>(tex_extent.height)},
        .res_scale = res_scale,
    };

    scheduler.Record([pipeline, layout, descriptor_set, area,
                      push_constants](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
        cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, layout, 0, descriptor_set, {});
        cmdbuf.pushConstants(layout, FILTER_PUSH_CONSTANT_RANGE.stageFlags,
                             FILTER_PUSH_CONSTANT_RANGE.offset, FILTER_PUSH_CONSTANT_RANGE.size,
                             &push_constants);
        const vk::Viewport viewport{
            .x = static_cast<float>(area.offset.x),
            .y = static_cast<float>(area.offset.y),
            .width = static_cast<float>(area.extent.width),
            .height = static_cast<float>(area.extent.height),
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        cmdbuf.setViewport(0, viewport);
        cmdbuf.setScissor(0, area);
        cmdbuf.draw(3, 1, 0, 0);
    });
    scheduler.MakeDirty(StateFlags::Pipeline);
}

} // namespace Vulkan
