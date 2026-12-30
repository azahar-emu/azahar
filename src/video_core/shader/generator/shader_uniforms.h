// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include "common/vector_math.h"
#include "video_core/pica/regs_lighting.h"

namespace Pica {
struct ShaderSetup;
} // namespace Pica

namespace Pica::Shader::Generator {

struct LightSrc {
    alignas(16) Common::Vec3f specular_0;
    alignas(16) Common::Vec3f specular_1;
    alignas(16) Common::Vec3f diffuse;
    alignas(16) Common::Vec3f ambient;
    alignas(16) Common::Vec3f position;
    alignas(16) Common::Vec3f spot_direction; // negated
    f32 dist_atten_bias;
    f32 dist_atten_scale;
    s32 spot_atten_enable;
};

/**
 * Uniform structure for the Uniform Buffer Object, all vectors must be 16-byte aligned
 * NOTE: Always keep a vec4 at the end. The GL spec is not clear wether the alignment at
 *       the end of a uniform block is included in UNIFORM_BLOCK_DATA_SIZE or not.
 *       Not following that rule will cause problems on some AMD drivers.
 */
struct FSUniformData {
    int framebuffer_scale;
    int alphatest_ref;
    float depth_scale;
    float depth_offset;
    float shadow_bias_constant;
    float shadow_bias_linear;
    int scissor_x1;
    int scissor_y1;
    int scissor_x2;
    int scissor_y2;
    int fog_lut_offset;
    int proctex_noise_lut_offset;
    int proctex_color_map_offset;
    int proctex_alpha_map_offset;
    int proctex_lut_offset;
    int proctex_diff_lut_offset;
    float proctex_bias;
    int shadow_texture_bias;
    alignas(16) std::array<Common::Vec4i, LightingRegs::NumLightingSampler / 4> lighting_lut_offset;
    alignas(16) Common::Vec3f fog_color;
    alignas(8) Common::Vec2f proctex_noise_f;
    alignas(8) Common::Vec2f proctex_noise_a;
    alignas(8) Common::Vec2f proctex_noise_p;
    alignas(16) Common::Vec3f lighting_global_ambient;
    std::array<LightSrc, 8> light_src;
    // A vec4 color for each of the six tev stages
    alignas(16) std::array<Common::Vec4f, 6> const_color;
    alignas(16) Common::Vec4f tev_combiner_buffer_color;
    alignas(16) Common::Vec3f tex_lod_bias;
    alignas(16) std::array<Common::Vec4f, 3> tex_border_color;
    alignas(16) Common::Vec4f blend_color;
    // d0, d1, sp, fr, rr, rg, rb
    alignas(16) std::array<Common::Vec4f, 2> lighting_lut_scale;
    // Color+alpha multipliers of stages 2i and 2i+1
    alignas(16) std::array<Common::Vec4f, 3> tev_scale;
    alignas(16) std::array<u32, 16> gas_lut; // 8 color differences, then 8 colors
    u32 gas_light_xy;
    u32 gas_light_z;
    u32 gas_light_z_color;
    u32 gas_delta_z_depth;
    float gas_attenuation;
    float gas_acc_max;
    int gas_acc_max_from_feedback;
    int gas_depth_density;
    int gas_depth_d16;
};

static_assert(sizeof(FSUniformData) == 0x5F0,
              "The size of the UniformData does not match the structure in the shader");
static_assert(sizeof(FSUniformData) < 16384,
              "UniformData structure must be less than 16kb as per the OpenGL spec");

struct VSUniformData {
    u32 enable_clip1;
    u32 flip_viewport;
    alignas(16) Common::Vec4f clip_coef;
#ifdef ENABLE_FREECAM
    alignas(16) std::array<Common::Vec4f, 4> freecam_matrix{
        Common::Vec4f{1.f, 0.f, 0.f, 0.f},
        Common::Vec4f{0.f, 1.f, 0.f, 0.f},
        Common::Vec4f{0.f, 0.f, 1.f, 0.f},
        Common::Vec4f{0.f, 0.f, 0.f, 1.f},
    };
    u32 freecam_skip_2d{1};
#endif
};
#ifdef ENABLE_FREECAM
static_assert(sizeof(VSUniformData) == 112,
              "The size of the VSUniformData does not match the structure in the shader");
#else
static_assert(sizeof(VSUniformData) == 32,
              "The size of the VSUniformData does not match the structure in the shader");
#endif
static_assert(sizeof(VSUniformData) < 16384,
              "VSUniformData structure must be less than 16kb as per the OpenGL spec");

/**
 * Uniform struct for the Uniform Buffer Object that contains PICA vertex/geometry shader uniforms.
 * NOTE: the same rule from UniformData also applies here.
 */
struct VSPicaUniformData {
    void SetFromRegs(const ShaderSetup& setup);

    alignas(16) std::array<Common::Vec4u, 4> i;
    alignas(16) std::array<Common::Vec4f, 96> f;
};
static_assert(sizeof(VSPicaUniformData) == 1600,
              "The size of the VSPicaUniformData does not match the structure in the shader");
static_assert(sizeof(VSPicaUniformData) < 16384,
              "VSPicaUniformData structure must be less than 16kb as per the OpenGL spec");

} // namespace Pica::Shader::Generator
