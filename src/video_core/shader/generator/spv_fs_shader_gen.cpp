// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <cstddef>
#include <boost/container/small_vector.hpp>
#include "video_core/shader/generator/pica_fs_config.h"
#include "video_core/shader/generator/shader_uniforms.h"
#include "video_core/shader/generator/spv_fs_shader_gen.h"

namespace Pica::Shader::Generator::SPIRV {

using Pica::FramebufferRegs;
using Pica::LightingRegs;
using Pica::RasterizerRegs;
using Pica::TexturingRegs;
using TevStageConfig = TexturingRegs::TevStageConfig;
using TextureType = TexturingRegs::TextureConfig::TextureType;

constexpr u32 SPIRV_VERSION_1_3 = 0x00010300;

FragmentModule::FragmentModule(const FSConfig& config_, const Profile& profile_)
    : Sirit::Module{SPIRV_VERSION_1_3}, config{config_}, profile{profile_},
      use_fragment_shader_barycentric{profile.has_fragment_shader_barycentric &&
                                      config.lighting.enable},
      use_fragment_shader_interlock(profile.has_fragment_shader_interlock),
      // TODO(wunk): Shadow-rendering must disable fp16 due to precision issues with certain stencil
      // values such as '1/255'(0.0039215686274509803), truncating to a stencil value of 0. More
      // careful rounding needs to be implemented here.
      use_float16{static_cast<bool>(profile.has_float16) && !config.framebuffer.shadow_rendering} {
    config.ApplyProfile(profile_);
    DefineArithmeticTypes();
    DefineUniformStructs();
    DefineInterface();
    for (u32 i = 0; i < NUM_TEX_UNITS; i++) {
        DefineTexSampler(i);
    }
    DefineShadowHelpers();
    DefineEntryPoint();
}

FragmentModule::~FragmentModule() = default;

void FragmentModule::Generate() {
    AddLabel(OpLabel());

    rounded_primary_color = Byteround(ToF16(OpLoad(f32vec_ids.Get(4), primary_color_id), 4), 4);
    primary_fragment_color = ConstF16(0.f, 0.f, 0.f, 0.f);
    secondary_fragment_color = ConstF16(0.f, 0.f, 0.f, 0.f);

    // Do not do any sort of processing if it's obvious we're not going to pass the alpha test
    if (config.framebuffer.alpha_test_func == Pica::FramebufferRegs::CompareFunc::Never) {
        OpKill();
        OpFunctionEnd();
        return;
    }

    // Append the scissor and depth tests
    WriteDepth();
    WriteScissor();

    // Write shader bytecode to emulate all enabled PICA lights
    WriteLighting();

    combiner_buffer = ConstF16(0.f, 0.f, 0.f, 0.f);
    next_combiner_buffer = ToF16(GetShaderDataMember(f32vec_ids.Get(4), ConstS32(26)), 4);
    combiner_output = ConstF16(0.f, 0.f, 0.f, 0.f);

    // Write shader bytecode to emulate PICA TEV stages
    for (u32 index = 0; index < config.texture.tev_stages.size(); ++index) {
        WriteTevStage(index);
    }

    WriteAlphaTestCondition(config.framebuffer.alpha_test_func);

    // Emulate the fog
    switch (config.texture.fog_mode) {
    case TexturingRegs::FogMode::Fog:
        WriteFog();
        break;
    case TexturingRegs::FogMode::Gas:
        WriteGas();
        // Return early due to unimplemented gas mode
        return;
    default:
        break;
    }

    if (config.framebuffer.shadow_rendering) {
        OpFunctionCall(TypeVoid(), write_shadow_func, depth,
                       ToF32(OpCompositeExtract(f16_id, combiner_output, 1)));
    } else {
        OpStore(gl_frag_depth_id, depth);

        Id color{Byteround(combiner_output, 4)};
        if (config.framebuffer.truncate_color) {
            color = ToF16(TruncateColor(ToF32(color, 4)), 4);
        }

        switch (config.framebuffer.logic_op) {
        case FramebufferRegs::LogicOp::Clear:
            color = ConstF16(0.f, 0.f, 0.f, 0.f);
            break;
        case FramebufferRegs::LogicOp::Set:
            color = ConstF16(1.f, 1.f, 1.f, 1.f);
            break;
        case FramebufferRegs::LogicOp::Copy:
            // Take the color output as-is
            break;
        case FramebufferRegs::LogicOp::CopyInverted:
            // out += "color = ~color;\n";
            break;
        case FramebufferRegs::LogicOp::NoOp:
            // We need to discard the color, but not necessarily the depth. This is not possible
            // with fragment shader alone, so we emulate this behavior with the color mask.
            break;
        default:
            LOG_CRITICAL(HW_GPU, "Unhandled logic_op {:x}",
                         static_cast<u32>(config.framebuffer.logic_op.Value()));
            UNIMPLEMENTED();
        }

        // Write output color
        OpStore(color_id, ToF32(color, 4));
    }

    OpReturn();
    OpFunctionEnd();
}

void FragmentModule::WriteDepth() {
    const Id input_pointer_id{TypePointer(spv::StorageClass::Input, f32_id)};
    const Id gl_frag_coord_z{
        OpLoad(f32_id, OpAccessChain(input_pointer_id, gl_frag_coord_id, ConstU32(2u)))};
    const Id z_over_w{OpFNegate(f32_id, gl_frag_coord_z)};
    const Id depth_scale{GetShaderDataMember(f32_id, ConstS32(2))};
    const Id depth_offset{GetShaderDataMember(f32_id, ConstS32(3))};
    depth = OpFma(f32_id, z_over_w, depth_scale, depth_offset);
    if (config.framebuffer.depthmap_enable == Pica::RasterizerRegs::DepthBuffering::WBuffering) {
        const Id gl_frag_coord_w{
            OpLoad(f32_id, OpAccessChain(input_pointer_id, gl_frag_coord_id, ConstU32(3u)))};
        depth = OpFDiv(f32_id, depth, gl_frag_coord_w);
    }
}

void FragmentModule::WriteScissor() {
    if (config.framebuffer.scissor_test_mode == RasterizerRegs::ScissorMode::Disabled) {
        return;
    }

    const Id gl_frag_coord{OpLoad(f32vec_ids.Get(4), gl_frag_coord_id)};
    const Id gl_frag_coord_xy{
        OpVectorShuffle(f32vec_ids.Get(2), gl_frag_coord, gl_frag_coord, 0, 1)};

    const Id scissor_x1{GetShaderDataMember(i32_id, ConstS32(6))};
    const Id scissor_y1{GetShaderDataMember(i32_id, ConstS32(7))};
    const Id scissor_1{OpCompositeConstruct(f32vec_ids.Get(2), OpConvertSToF(f32_id, scissor_x1),
                                            OpConvertSToF(f32_id, scissor_y1))};

    const Id scissor_x2{GetShaderDataMember(i32_id, ConstS32(8))};
    const Id scissor_y2{GetShaderDataMember(i32_id, ConstS32(9))};
    const Id scissor_2{OpCompositeConstruct(f32vec_ids.Get(2), OpConvertSToF(f32_id, scissor_x2),
                                            OpConvertSToF(f32_id, scissor_y2))};

    const Id cond1{OpFOrdGreaterThanEqual(bvec_ids.Get(2), gl_frag_coord_xy, scissor_1)};
    const Id cond2{OpFOrdLessThan(bvec_ids.Get(2), gl_frag_coord_xy, scissor_2)};

    Id result{OpAll(bool_id, OpCompositeConstruct(bvec_ids.Get(4), cond1, cond2))};
    if (config.framebuffer.scissor_test_mode == RasterizerRegs::ScissorMode::Include) {
        result = OpLogicalNot(bool_id, result);
    }

    const Id merge_block{OpLabel()};
    const Id kill_label{OpLabel()};
    OpSelectionMerge(merge_block, spv::SelectionControlMask::MaskNone);
    OpBranchConditional(result, kill_label, merge_block);

    AddLabel(kill_label);
    OpKill();

    AddLabel(merge_block);
}

void FragmentModule::WriteFog() {
    // Get index into fog LUT
    Id fog_index{};
    if (config.texture.fog_flip) {
        fog_index = OpFMul(f16_id, OpFSub(f16_id, ConstF16(1.f), ToF16(depth)), ConstF16(128.f));
    } else {
        fog_index = OpFMul(f16_id, ToF16(depth), ConstF16(128.f));
    }

    // Generate clamped fog factor from LUT for given fog index
    const Id fog_i{OpFClamp(f16_id, OpFloor(f16_id, fog_index), ConstF16(0.f), ConstF16(127.f))};
    const Id fog_f{OpFSub(f16_id, fog_index, fog_i)};
    const Id fog_lut_offset{GetShaderDataMember(i32_id, ConstS32(10))};
    const Id coord{OpIAdd(i32_id, OpConvertFToS(i32_id, fog_i), fog_lut_offset)};
    if (!Sirit::ValidId(texture_buffer_lut_lf)) {
        texture_buffer_lut_lf = OpLoad(image_buffer_id, texture_buffer_lut_lf_id);
    }
    const Id fog_lut_entry_rgba{
        ToF16(OpImageFetch(f32vec_ids.Get(4), texture_buffer_lut_lf, coord), 4)};
    const Id fog_lut_r{OpCompositeExtract(f16_id, fog_lut_entry_rgba, 0)};
    const Id fog_lut_g{OpCompositeExtract(f16_id, fog_lut_entry_rgba, 1)};
    Id fog_factor{OpFma(f16_id, fog_f, fog_lut_g, fog_lut_r)};
    fog_factor = OpFClamp(f16_id, fog_factor, ConstF16(0.f), ConstF16(1.f));

    // Blend the fog
    const Id tex_env_rgb{
        OpVectorShuffle(f16vec_ids.Get(3), combiner_output, combiner_output, 0, 1, 2)};
    const Id fog_color{ToF16(GetShaderDataMember(f32vec_ids.Get(3), ConstS32(19)), 3)};
    const Id fog_factor_rgb{
        OpCompositeConstruct(f16vec_ids.Get(3), fog_factor, fog_factor, fog_factor)};
    const Id fog_result{OpFMix(f16vec_ids.Get(3), fog_color, tex_env_rgb, fog_factor_rgb)};
    combiner_output = OpVectorShuffle(f16vec_ids.Get(4), fog_result, combiner_output, 0, 1, 2, 6);
}

void FragmentModule::WriteGas() {
    // TODO: Implement me
    LOG_CRITICAL(Render, "Unimplemented gas mode");
    // Replace the output color with a transparent pixel,
    // (just discarding the pixel causes graphical issues
    // in some MH games).
    OpStore(color_id, ConstF32(0.f, 0.f, 0.f, 0.f));

    OpReturn();
    OpFunctionEnd();
}

void FragmentModule::WriteLighting() {
    if (!config.lighting.enable) {
        return;
    }

    const auto& lighting = config.lighting;

    // Compute fragment normals and tangents
    const auto perturbation = [&]() -> Id {
        const Id texel{
            OpFunctionCall(f16vec_ids.Get(4), sample_tex_unit_func[lighting.bump_selector])};
        const Id texel_rgb{OpVectorShuffle(f16vec_ids.Get(3), texel, texel, 0, 1, 2)};
        const Id rgb_mul_two{OpVectorTimesScalar(f16vec_ids.Get(3), texel_rgb, ConstF16(2.f))};
        return OpFSub(f16vec_ids.Get(3), rgb_mul_two, ConstF16(1.f, 1.f, 1.f));
    };

    Id surface_normal{};
    Id surface_tangent{};
    if (lighting.bump_mode == LightingRegs::LightingBumpMode::NormalMap) {
        // Bump mapping is enabled using a normal map
        surface_normal = perturbation();

        // Recompute Z-component of perturbation if 'renorm' is enabled, this provides a higher
        // precision result
        if (lighting.bump_renorm) {
            const Id normal_x{OpCompositeExtract(f16_id, surface_normal, 0)};
            const Id normal_y{OpCompositeExtract(f16_id, surface_normal, 1)};
            const Id y_mul_y{OpFMul(f16_id, normal_y, normal_y)};
            const Id val{OpFSub(f16_id, ConstF16(1.f), OpFma(f16_id, normal_x, normal_x, y_mul_y))};
            const Id normal_z{OpSqrt(f16_id, OpFMax(f16_id, val, ConstF16(0.f)))};
            surface_normal = OpCompositeConstruct(f16vec_ids.Get(3), normal_x, normal_y, normal_z);
        }

        // The tangent vector is not perturbed by the normal map and is just a unit vector.
        surface_tangent = ConstF16(1.f, 0.f, 0.f);
    } else if (lighting.bump_mode == LightingRegs::LightingBumpMode::TangentMap) {
        // Bump mapping is enabled using a tangent map
        surface_tangent = perturbation();

        // Mathematically, recomputing Z-component of the tangent vector won't affect the relevant
        // computation below, which is also confirmed on 3DS. So we don't bother recomputing here
        // even if 'renorm' is enabled.

        // The normal vector is not perturbed by the tangent map and is just a unit vector.
        surface_normal = ConstF16(0.f, 0.f, 1.f);
    } else {
        // No bump mapping - surface local normal and tangent are just unit vectors
        surface_normal = ConstF16(0.f, 0.f, 1.f);
        surface_tangent = ConstF16(1.f, 0.f, 0.f);
    }

    // Rotate the vector v by the quaternion q
    const auto quaternion_rotate = [this](Id q, Id v) -> Id {
        const Id q_xyz{OpVectorShuffle(f16vec_ids.Get(3), q, q, 0, 1, 2)};
        const Id q_xyz_cross_v{OpCross(f16vec_ids.Get(3), q_xyz, v)};
        const Id q_w{OpCompositeExtract(f16_id, q, 3)};
        const Id val1{OpFAdd(f16vec_ids.Get(3), q_xyz_cross_v,
                             OpVectorTimesScalar(f16vec_ids.Get(3), v, q_w))};
        const Id val2{OpVectorTimesScalar(f16vec_ids.Get(3),
                                          OpCross(f16vec_ids.Get(3), q_xyz, val1), ConstF16(2.f))};
        return OpFAdd(f16vec_ids.Get(3), v, val2);
    };

    // Perform quaternion correction in the fragment shader if fragment_shader_barycentric is
    // supported.
    Id normquat{};
    if (use_fragment_shader_barycentric) {
        const auto are_quaternions_opposite = [&](Id qa, Id qb) {
            const Id dot_q{OpDot(f32_id, qa, qb)};
            const Id dot_le_zero{OpFOrdLessThan(bool_id, dot_q, ConstF32(0.f))};
            return OpCompositeConstruct(bvec_ids.Get(4), dot_le_zero, dot_le_zero, dot_le_zero,
                                        dot_le_zero);
        };

        const Id input_pointer_id{TypePointer(spv::StorageClass::Input, f32vec_ids.Get(4))};
        const Id normquat_0{
            OpLoad(f32vec_ids.Get(4), OpAccessChain(input_pointer_id, normquat_id, ConstS32(0)))};
        const Id normquat_1{
            OpLoad(f32vec_ids.Get(4), OpAccessChain(input_pointer_id, normquat_id, ConstS32(1)))};
        const Id normquat_1_correct{OpSelect(f32vec_ids.Get(4),
                                             are_quaternions_opposite(normquat_0, normquat_1),
                                             OpFNegate(f32vec_ids.Get(4), normquat_1), normquat_1)};
        const Id normquat_2{
            OpLoad(f32vec_ids.Get(4), OpAccessChain(input_pointer_id, normquat_id, ConstS32(2)))};
        const Id normquat_2_correct{OpSelect(f32vec_ids.Get(4),
                                             are_quaternions_opposite(normquat_0, normquat_2),
                                             OpFNegate(f32vec_ids.Get(4), normquat_2), normquat_2)};
        const Id bary_coord{OpLoad(f32vec_ids.Get(3), gl_bary_coord_id)};
        const Id bary_coord_x{OpCompositeExtract(f32_id, bary_coord, 0)};
        const Id bary_coord_y{OpCompositeExtract(f32_id, bary_coord, 1)};
        const Id bary_coord_z{OpCompositeExtract(f32_id, bary_coord, 2)};
        const Id normquat_0_final{OpVectorTimesScalar(f32vec_ids.Get(4), normquat_0, bary_coord_x)};
        const Id normquat_1_final{
            OpVectorTimesScalar(f32vec_ids.Get(4), normquat_1_correct, bary_coord_y)};
        const Id normquat_2_final{
            OpVectorTimesScalar(f32vec_ids.Get(4), normquat_2_correct, bary_coord_z)};
        normquat = OpFAdd(f32vec_ids.Get(4), normquat_0_final,
                          OpFAdd(f32vec_ids.Get(4), normquat_1_final, normquat_2_final));
    } else {
        normquat = OpLoad(f32vec_ids.Get(4), normquat_id);
    }
    normquat = ToF16(normquat, 4);

    // Rotate the surface-local normal by the interpolated normal quaternion to convert it to
    // eyespace.
    const Id normalized_normquat{F16SafeNormalize(normquat, 4)};
    const Id normal{quaternion_rotate(normalized_normquat, surface_normal)};
    const Id tangent{quaternion_rotate(normalized_normquat, surface_tangent)};

    Id shadow{ConstF16(1.f, 1.f, 1.f, 1.f)};
    if (lighting.enable_shadow) {
        shadow = OpFunctionCall(f16vec_ids.Get(4), sample_tex_unit_func[lighting.shadow_selector]);
        if (lighting.shadow_invert) {
            shadow = OpFSub(f16vec_ids.Get(4), ConstF16(1.f, 1.f, 1.f, 1.f), shadow);
        }
    }

    const auto lookup_lighting_lut_unsigned = [this](Id lut_index, Id pos) -> Id {
        const Id pos_floor{OpFloor(f16_id, OpFMul(f16_id, pos, ConstF16(256.f)))};
        const Id index_float{OpFClamp(f16_id, pos_floor, ConstF16(0.f), ConstF16(255.f))};
        const Id index{OpConvertFToS(i32_id, index_float)};
        const Id neg_index{OpFNegate(f16_id, OpConvertSToF(f16_id, index))};
        const Id delta{OpFma(f16_id, pos, ConstF16(256.f), neg_index)};
        return LookupLightingLUT(lut_index, index, delta);
    };

    const auto lookup_lighting_lut_signed = [this](Id lut_index, Id pos) -> Id {
        const Id pos_floor{OpFloor(f16_id, OpFMul(f16_id, pos, ConstF16(128.f)))};
        const Id index_float{OpFClamp(f16_id, pos_floor, ConstF16(-128.f), ConstF16(127.f))};
        const Id index{OpConvertFToS(i32_id, index_float)};
        const Id neg_index{OpFNegate(f16_id, OpConvertSToF(f16_id, index))};
        const Id delta{OpFma(f16_id, pos, ConstF16(128.f), neg_index)};
        const Id increment{
            OpSelect(i32_id, OpSLessThan(bool_id, index, ConstS32(0)), ConstS32(256), ConstS32(0))};
        return LookupLightingLUT(lut_index, OpIAdd(i32_id, index, increment), delta);
    };

    // Samples the specified lookup table for specular lighting
    const Id view{ToF16(OpLoad(f32vec_ids.Get(3), view_id), 3)};
    // Define lighting globals
    Id diffuse_sum{ConstF16(0.f, 0.f, 0.f, 1.f)};
    Id specular_sum{ConstF16(0.f, 0.f, 0.f, 1.f)};
    Id light_vector{ConstF16(0.f, 0.f, 0.f)};
    Id light_distance{ConstF16(0.f)};
    Id spot_dir{ConstF16(0.f, 0.f, 0.f)};
    Id half_vector{ConstF16(0.f, 0.f, 0.f)};
    Id dot_product{ConstF16(0.f)};
    Id clamp_highlights{ConstF16(1.f)};
    Id geo_factor{ConstF16(1.f)};

    const auto get_lut_value = [&](LightingRegs::LightingSampler sampler, u32 light_num,
                                   LightingRegs::LightingLutInput input, bool abs) -> Id {
        Id index{};
        switch (input) {
        case LightingRegs::LightingLutInput::NH:
            index = OpDot(f16_id, normal, F16SafeNormalize(half_vector));
            break;
        case LightingRegs::LightingLutInput::VH:
            index = OpDot(f16_id, F16SafeNormalize(view), F16SafeNormalize(half_vector));
            break;
        case LightingRegs::LightingLutInput::NV:
            index = OpDot(f16_id, normal, F16SafeNormalize(view));
            break;
        case LightingRegs::LightingLutInput::LN:
            index = OpDot(f16_id, light_vector, normal);
            break;
        case LightingRegs::LightingLutInput::SP:
            index = OpDot(f16_id, light_vector, spot_dir);
            break;
        case LightingRegs::LightingLutInput::CP:
            // CP input is only available with configuration 7
            if (lighting.config == LightingRegs::LightingConfig::Config7) {
                // Note: even if the normal vector is modified by normal map, which is not the
                // normal of the tangent plane anymore, the half angle vector is still projected
                // using the modified normal vector.
                const Id normalized_half_vector{F16SafeNormalize(half_vector)};
                const Id normal_dot_half_vector{OpDot(f16_id, normal, normalized_half_vector)};
                const Id normal_mul_dot{
                    OpVectorTimesScalar(f16vec_ids.Get(3), normal, normal_dot_half_vector)};
                const Id half_angle_proj{
                    OpFSub(f16vec_ids.Get(3), normalized_half_vector, normal_mul_dot)};

                // Note: the half angle vector projection is confirmed not normalized before the dot
                // product. The result is in fact not cos(phi) as the name suggested.
                index = OpDot(f16_id, half_angle_proj, tangent);
            } else {
                index = ConstF16(0.f);
            }
            break;
        default:
            LOG_CRITICAL(HW_GPU, "Unknown lighting LUT input {}", (int)input);
            UNIMPLEMENTED();
            index = ConstF16(0.f);
            break;
        }

        const Id sampler_index{ConstS32(static_cast<s32>(sampler))};
        if (abs) {
            // LUT index is in the range of (0.0, 1.0)
            index = lighting.lights[light_num].two_sided_diffuse
                        ? OpFAbs(f16_id, index)
                        : OpFMax(f16_id, index, ConstF16(0.f));
            return lookup_lighting_lut_unsigned(sampler_index, index);
        } else {
            // LUT index is in the range of (-1.0, 1.0)
            return lookup_lighting_lut_signed(sampler_index, index);
        }
    };

    // Scale of a lighting LUT (0 to 6 for d0, d1, sp, fr, rr, rg, rb), from the uniforms
    const auto lut_scale = [this](s32 lut) -> Id {
        return ToF16(
            GetShaderDataMember(f32_id, ConstS32(30), ConstS32(lut / 4), ConstS32(lut % 4)));
    };

    // Load the LUT texture outside the conditional attenuation blocks, so that every lookup can
    // use the same load
    if (!Sirit::ValidId(texture_buffer_lut_lf)) {
        texture_buffer_lut_lf = OpLoad(image_buffer_id, texture_buffer_lut_lf_id);
    }

    // Write the code to emulate each enabled light
    for (u32 light_index = 0; light_index < lighting.src_num; ++light_index) {
        const auto& light_config = lighting.lights[light_index];

        const auto GetLightMember = [&](s32 member) -> Id {
            const Id member_type = member < 6 ? f32vec_ids.Get(3) : member < 8 ? f32_id : i32_id;
            const Id light_num{
                ConstS32(static_cast<s32>(lighting.lights[light_index].num.Value()))};
            const Id member_value{
                GetShaderDataMember(member_type, ConstS32(24), light_num, ConstS32(member))};
            if (member < 8) {
                return ToF16(member_value, member < 6 ? 3 : 1);
            } else {
                return member_value;
            }
        };

        // Compute light vector (directional or positional)
        const Id light_position{GetLightMember(4)};
        if (light_config.directional) {
            light_vector = light_position;
        } else {
            light_vector = OpFAdd(f16vec_ids.Get(3), light_position, view);
        }

        // These values can overflow fp16 at times. Compute normalize and length as fp32 and cast
        // back down to fp16.
        light_distance = ToF16(OpLength(f32_id, ToF32(light_vector, 3)));
        light_vector = F16SafeNormalize(light_vector);

        spot_dir = GetLightMember(5);
        half_vector = OpFAdd(f16vec_ids.Get(3), F16SafeNormalize(view), light_vector);

        // Compute dot product of light_vector and normal, adjust if lighting is one-sided or
        // two-sided
        if (light_config.two_sided_diffuse) {
            dot_product = OpFAbs(f16_id, OpDot(f16_id, light_vector, normal));
        } else {
            dot_product = OpFMax(f16_id, OpDot(f16_id, light_vector, normal), ConstF16(0.f));
        }

        // If enabled, clamp specular component if lighting result is zero
        if (lighting.clamp_highlights) {
            clamp_highlights = OpFSign(f16_id, dot_product);
        }

        // Computes an attenuation only when the light enables it in its uniforms
        const auto enabled_atten = [&](s32 enable_member, const auto& compute) -> Id {
            const Id enabled{OpINotEqual(bool_id, GetLightMember(enable_member), ConstS32(0))};
            const Id enabled_label{OpLabel()};
            const Id disabled_label{OpLabel()};
            const Id end_label{OpLabel()};
            OpSelectionMerge(end_label, spv::SelectionControlMask::MaskNone);
            OpBranchConditional(enabled, enabled_label, disabled_label);
            AddLabel(enabled_label);
            const Id value{compute()};
            OpBranch(end_label);
            AddLabel(disabled_label);
            OpBranch(end_label);
            AddLabel(end_label);
            return OpPhi(f16_id, value, enabled_label, ConstF16(1.f), disabled_label);
        };

        // If enabled, compute spot light attenuation value
        Id spot_atten{ConstF16(1.f)};
        if (lighting.spot_atten) {
            spot_atten = enabled_atten(8, [&] {
                const Id value{get_lut_value(
                    LightingRegs::SpotlightAttenuationSampler(light_config.num), light_config.num,
                    lighting.lut_sp.type, lighting.lut_sp.abs_input)};
                return OpFMul(f16_id, lut_scale(2), value);
            });
        }

        // If enabled, compute distance attenuation value
        Id dist_atten{ConstF16(1.f)};
        if (light_config.dist_atten_enable) {
            const Id dist_atten_scale{GetLightMember(7)};
            const Id dist_atten_bias{GetLightMember(6)};
            const Id index{OpFma(f16_id, dist_atten_scale, light_distance, dist_atten_bias)};
            const Id clamped_index{OpFClamp(f16_id, index, ConstF16(0.f), ConstF16(1.f))};
            const Id sampler{ConstS32(
                static_cast<s32>(LightingRegs::DistanceAttenuationSampler(light_config.num)))};
            dist_atten = lookup_lighting_lut_unsigned(sampler, clamped_index);
        }

        if (light_config.geometric_factor_0 || light_config.geometric_factor_1) {
            geo_factor = OpDot(f16_id, half_vector, half_vector);
            const Id dot_div_geo{
                OpFMin(f16_id, OpFDiv(f16_id, dot_product, geo_factor), ConstF16(1.f))};
            const Id is_geo_factor_zero{OpFOrdEqual(bool_id, geo_factor, ConstF16(0.f))};
            geo_factor = OpSelect(f16_id, is_geo_factor_zero, ConstF16(0.f), dot_div_geo);
        }

        // Specular 0 component
        Id d0_lut_value{ConstF16(1.f)};
        if (lighting.lut_d0.enable &&
            LightingRegs::IsLightingSamplerSupported(
                lighting.config, LightingRegs::LightingSampler::Distribution0)) {
            // Lookup specular "distribution 0" LUT value
            const Id value{get_lut_value(LightingRegs::LightingSampler::Distribution0,
                                         light_config.num, lighting.lut_d0.type,
                                         lighting.lut_d0.abs_input)};
            d0_lut_value = OpFMul(f16_id, lut_scale(0), value);
        }

        Id specular_0{OpVectorTimesScalar(f16vec_ids.Get(3), GetLightMember(0), d0_lut_value)};
        if (light_config.geometric_factor_0) {
            specular_0 = OpVectorTimesScalar(f16vec_ids.Get(3), specular_0, geo_factor);
        }

        // If enabled, lookup ReflectRed value, otherwise, 1.0 is used
        Id refl_value_r{ConstF16(1.f)};
        if (lighting.lut_rr.enable &&
            LightingRegs::IsLightingSamplerSupported(lighting.config,
                                                     LightingRegs::LightingSampler::ReflectRed)) {
            const Id value{get_lut_value(LightingRegs::LightingSampler::ReflectRed,
                                         light_config.num, lighting.lut_rr.type,
                                         lighting.lut_rr.abs_input)};

            refl_value_r = OpFMul(f16_id, lut_scale(4), value);
        }

        // If enabled, lookup ReflectGreen value, otherwise, ReflectRed value is used
        Id refl_value_g{refl_value_r};
        if (lighting.lut_rg.enable &&
            LightingRegs::IsLightingSamplerSupported(lighting.config,
                                                     LightingRegs::LightingSampler::ReflectGreen)) {
            const Id value{get_lut_value(LightingRegs::LightingSampler::ReflectGreen,
                                         light_config.num, lighting.lut_rg.type,
                                         lighting.lut_rg.abs_input)};

            refl_value_g = OpFMul(f16_id, lut_scale(5), value);
        }

        // If enabled, lookup ReflectBlue value, otherwise, ReflectRed value is used
        Id refl_value_b{refl_value_r};
        if (lighting.lut_rb.enable &&
            LightingRegs::IsLightingSamplerSupported(lighting.config,
                                                     LightingRegs::LightingSampler::ReflectBlue)) {
            const Id value{get_lut_value(LightingRegs::LightingSampler::ReflectBlue,
                                         light_config.num, lighting.lut_rb.type,
                                         lighting.lut_rb.abs_input)};
            refl_value_b = OpFMul(f16_id, lut_scale(6), value);
        }

        // Specular 1 component
        Id d1_lut_value{ConstF16(1.f)};
        if (lighting.lut_d1.enable &&
            LightingRegs::IsLightingSamplerSupported(
                lighting.config, LightingRegs::LightingSampler::Distribution1)) {
            // Lookup specular "distribution 1" LUT value
            const Id value{get_lut_value(LightingRegs::LightingSampler::Distribution1,
                                         light_config.num, lighting.lut_d1.type,
                                         lighting.lut_d1.abs_input)};
            d1_lut_value = OpFMul(f16_id, lut_scale(1), value);
        }

        const Id refl_value{
            OpCompositeConstruct(f16vec_ids.Get(3), refl_value_r, refl_value_g, refl_value_b)};
        const Id light_specular_1{GetLightMember(1)};
        Id specular_1{OpFMul(f16vec_ids.Get(3),
                             OpVectorTimesScalar(f16vec_ids.Get(3), refl_value, d1_lut_value),
                             light_specular_1)};
        if (light_config.geometric_factor_1) {
            specular_1 = OpVectorTimesScalar(f16vec_ids.Get(3), specular_1, geo_factor);
        }

        // Fresnel
        // Note: only the last entry in the light slots applies the Fresnel factor
        if (light_index == lighting.src_num - 1 && lighting.lut_fr.enable &&
            LightingRegs::IsLightingSamplerSupported(lighting.config,
                                                     LightingRegs::LightingSampler::Fresnel)) {
            // Lookup fresnel LUT value
            Id value{get_lut_value(LightingRegs::LightingSampler::Fresnel, light_config.num,
                                   lighting.lut_fr.type, lighting.lut_fr.abs_input)};
            value = OpFMul(f16_id, lut_scale(3), value);

            // Enabled for diffuse lighting alpha component
            if (lighting.enable_primary_alpha) {
                diffuse_sum = OpCompositeInsert(f16vec_ids.Get(4), value, diffuse_sum, 3);
            }

            // Enabled for the specular lighting alpha component
            if (lighting.enable_secondary_alpha) {
                specular_sum = OpCompositeInsert(f16vec_ids.Get(4), value, specular_sum, 3);
            }
        }

        const bool shadow_primary_enable = lighting.shadow_primary && light_config.shadow_enable;
        const bool shadow_secondary_enable =
            lighting.shadow_secondary && light_config.shadow_enable;
        const Id shadow_rgb{OpVectorShuffle(f16vec_ids.Get(3), shadow, shadow, 0, 1, 2)};

        const Id light_diffuse{GetLightMember(2)};
        const Id light_ambient{GetLightMember(3)};
        Id diffuse_mul_dot{OpVectorTimesScalar(f16vec_ids.Get(3), light_diffuse, dot_product)};

        // Shadow only attenuates diffuse, not the light's ambient
        if (shadow_primary_enable) {
            diffuse_mul_dot = OpFMul(f16vec_ids.Get(3), diffuse_mul_dot, shadow_rgb);
        }

        // Compute primary fragment color (diffuse lighting) function
        Id diffuse_sum_rgb{OpFAdd(f16vec_ids.Get(3), diffuse_mul_dot, light_ambient)};
        diffuse_sum_rgb = OpVectorTimesScalar(f16vec_ids.Get(3), diffuse_sum_rgb, dist_atten);
        diffuse_sum_rgb = OpVectorTimesScalar(f16vec_ids.Get(3), diffuse_sum_rgb, spot_atten);

        // Compute secondary fragment color (specular lighting) function
        const Id specular_01{OpFAdd(f16vec_ids.Get(3), specular_0, specular_1)};
        Id specular_sum_rgb{OpVectorTimesScalar(f16vec_ids.Get(3), specular_01, clamp_highlights)};
        specular_sum_rgb = OpVectorTimesScalar(f16vec_ids.Get(3), specular_sum_rgb, dist_atten);
        specular_sum_rgb = OpVectorTimesScalar(f16vec_ids.Get(3), specular_sum_rgb, spot_atten);
        if (shadow_secondary_enable) {
            specular_sum_rgb = OpFMul(f16vec_ids.Get(3), specular_sum_rgb, shadow_rgb);
        }

        // Accumulate the fragment colors
        const Id diffuse_sum_rgba{PadVectorF16(diffuse_sum_rgb, f16vec_ids.Get(4), 0.f)};
        const Id specular_sum_rgba{PadVectorF16(specular_sum_rgb, f16vec_ids.Get(4), 0.f)};
        diffuse_sum = OpFAdd(f16vec_ids.Get(4), diffuse_sum, diffuse_sum_rgba);
        specular_sum = OpFAdd(f16vec_ids.Get(4), specular_sum, specular_sum_rgba);
    }

    // Apply shadow attenuation to alpha components if enabled
    if (lighting.shadow_alpha) {
        const Id shadow_a{OpCompositeExtract(f16_id, shadow, 3)};
        const Id shadow_a_vec{
            OpCompositeConstruct(f16vec_ids.Get(4), ConstF16(1.f, 1.f, 1.f), shadow_a)};
        if (lighting.enable_primary_alpha) {
            diffuse_sum = OpFMul(f16vec_ids.Get(4), diffuse_sum, shadow_a_vec);
        }
        if (lighting.enable_secondary_alpha) {
            specular_sum = OpFMul(f16vec_ids.Get(4), specular_sum, shadow_a_vec);
        }
    }

    // Apply ambient lighting
    const Id lighting_global_ambient{
        ToF16(GetShaderDataMember(f32vec_ids.Get(3), ConstS32(23)), 3)};
    const Id lighting_global_ambient_rgba{
        PadVectorF16(lighting_global_ambient, f16vec_ids.Get(4), 0.f)};
    diffuse_sum = OpFAdd(f16vec_ids.Get(4), diffuse_sum, lighting_global_ambient_rgba);

    // Final lighting
    const Id zero_vec{ConstF16(0.f, 0.f, 0.f, 0.f)};
    const Id one_vec{ConstF16(1.f, 1.f, 1.f, 1.f)};
    primary_fragment_color = OpFClamp(f16vec_ids.Get(4), diffuse_sum, zero_vec, one_vec);
    secondary_fragment_color = OpFClamp(f16vec_ids.Get(4), specular_sum, zero_vec, one_vec);
}

void FragmentModule::WriteTevStage(s32 index) {
    const TexturingRegs::TevStageConfig stage = config.texture.tev_stages[index];

    // Detects if a TEV stage is configured to be skipped (to avoid generating unnecessary code)
    const auto is_passthrough_tev_stage = [](const TevStageConfig& stage) {
        return (stage.color_op == TevStageConfig::Operation::Replace &&
                stage.alpha_op == TevStageConfig::Operation::Replace &&
                stage.color_source1 == TevStageConfig::Source::Previous &&
                stage.alpha_source1 == TevStageConfig::Source::Previous &&
                stage.color_modifier1 == TevStageConfig::ColorModifier::SourceColor &&
                stage.alpha_modifier1 == TevStageConfig::AlphaModifier::SourceAlpha &&
                stage.GetColorMultiplier() == 1 && stage.GetAlphaMultiplier() == 1);
    };

    if (!is_passthrough_tev_stage(stage)) {
        color_results_1 = AppendColorModifier(stage.color_modifier1, stage.color_source1, index);
        color_results_2 = AppendColorModifier(stage.color_modifier2, stage.color_source2, index);
        color_results_3 = AppendColorModifier(stage.color_modifier3, stage.color_source3, index);

        // Round the output of each TEV stage to maintain the PICA's 8 bits of precision
        Id color_output{Byteround(AppendColorCombiner(stage.color_op), 3)};
        Id alpha_output{};

        if (stage.color_op == TevStageConfig::Operation::Dot3_RGBA) {
            // result of Dot3_RGBA operation is also placed to the alpha component
            alpha_output = OpCompositeExtract(f16_id, color_output, 0);
        } else {
            alpha_results_1 =
                AppendAlphaModifier(stage.alpha_modifier1, stage.alpha_source1, index);
            alpha_results_2 =
                AppendAlphaModifier(stage.alpha_modifier2, stage.alpha_source2, index);
            alpha_results_3 =
                AppendAlphaModifier(stage.alpha_modifier3, stage.alpha_source3, index);

            alpha_output = Byteround(AppendAlphaCombiner(stage.alpha_op));
        }

        const Id color_scale{ToF16(GetShaderDataMember(f32_id, ConstS32(31), ConstS32(index / 2),
                                                       ConstS32((index % 2) * 2)))};
        const Id alpha_scale{ToF16(GetShaderDataMember(f32_id, ConstS32(31), ConstS32(index / 2),
                                                       ConstS32((index % 2) * 2 + 1)))};
        color_output = OpVectorTimesScalar(f16vec_ids.Get(3), color_output, color_scale);
        color_output = OpFClamp(f16vec_ids.Get(3), color_output, ConstF16(0.f, 0.f, 0.f),
                                ConstF16(1.f, 1.f, 1.f));
        alpha_output = OpFMul(f16_id, alpha_output, alpha_scale);
        alpha_output = OpFClamp(f16_id, alpha_output, ConstF16(0.f), ConstF16(1.f));
        combiner_output = OpCompositeConstruct(f16vec_ids.Get(4), color_output, alpha_output);
    }

    combiner_buffer = next_combiner_buffer;
    if (config.TevStageUpdatesCombinerBufferColor(index)) {
        next_combiner_buffer =
            OpVectorShuffle(f16vec_ids.Get(4), combiner_output, next_combiner_buffer, 0, 1, 2, 7);
    }

    if (config.TevStageUpdatesCombinerBufferAlpha(index)) {
        next_combiner_buffer =
            OpVectorShuffle(f16vec_ids.Get(4), next_combiner_buffer, combiner_output, 0, 1, 2, 7);
    }
}

using ProcTexClamp = TexturingRegs::ProcTexClamp;
using ProcTexShift = TexturingRegs::ProcTexShift;
using ProcTexCombiner = TexturingRegs::ProcTexCombiner;
using ProcTexFilter = TexturingRegs::ProcTexFilter;

void FragmentModule::WriteAlphaTestCondition(FramebufferRegs::CompareFunc func) {
    using CompareFunc = FramebufferRegs::CompareFunc;

    // The compare func is to keep the fragment so we invert it to discard it
    const auto compare = [this, func](Id alpha, Id alphatest_ref) {
        switch (func) {
        case CompareFunc::Equal:
            return OpINotEqual(bool_id, alpha, alphatest_ref);
        case CompareFunc::NotEqual:
            return OpIEqual(bool_id, alpha, alphatest_ref);
        case CompareFunc::LessThan:
            return OpSGreaterThanEqual(bool_id, alpha, alphatest_ref);
        case CompareFunc::LessThanOrEqual:
            return OpSGreaterThan(bool_id, alpha, alphatest_ref);
        case CompareFunc::GreaterThan:
            return OpSLessThanEqual(bool_id, alpha, alphatest_ref);
        case CompareFunc::GreaterThanOrEqual:
            return OpSLessThan(bool_id, alpha, alphatest_ref);
        default:
            return Id{};
        }
    };

    // Don't check for kill, this is done earlier
    switch (func) {
    case CompareFunc::Always: // Do nothing
        break;
    case CompareFunc::Equal:
    case CompareFunc::NotEqual:
    case CompareFunc::LessThan:
    case CompareFunc::LessThanOrEqual:
    case CompareFunc::GreaterThan:
    case CompareFunc::GreaterThanOrEqual: {
        const Id alpha_scaled{
            OpFMul(f16_id, OpCompositeExtract(f16_id, combiner_output, 3), ConstF16(255.f))};
        // OpConvertFToS will truncate(round towards zero) the value, but we want to round to
        // the nearest integer instead with OpRound so that alpha-tests are consistent.
        const Id alpha_int{OpConvertFToS(i32_id, OpRound(f16_id, alpha_scaled))};
        const Id alphatest_ref{GetShaderDataMember(i32_id, ConstS32(1))};
        const Id alpha_comp_ref{compare(alpha_int, alphatest_ref)};
        const Id kill_label{OpLabel()};
        const Id keep_label{OpLabel()};
        OpSelectionMerge(keep_label, spv::SelectionControlMask::MaskNone);
        OpBranchConditional(alpha_comp_ref, kill_label, keep_label);
        AddLabel(kill_label);
        OpKill();
        AddLabel(keep_label);
        break;
    }
    default:
        LOG_CRITICAL(Render, "Unknown alpha test condition {}", func);
        break;
    }
}

void FragmentModule::DefineShadowHelpers() {
    if (!config.framebuffer.shadow_rendering) {
        return;
    }

    // UpdateShadow
    {
        const Id update_shadow_type{TypeFunction(u32_id, u32_id, u32_id, u32_id)};
        update_shadow_func =
            Name(OpFunction(u32_id, spv::FunctionControlMask::MaskNone, update_shadow_type),
                 "UpdateShadow");
        const Id pixel_arg{OpFunctionParameter(u32_id)};
        const Id d_arg{OpFunctionParameter(u32_id)};
        const Id s_arg{OpFunctionParameter(u32_id)};
        AddLabel(OpLabel());
        const Id u32x2_ptr_id{TypePointer(spv::StorageClass::Function, u32vec_ids.Get(2))};
        const Id ref{AddLocalVariable(u32x2_ptr_id, spv::StorageClass::Function)};
        const Id ref_value{DecodeShadow(pixel_arg)};
        OpStore(ref, ref_value);

        // d < ref.x
        If(
            [&]() -> Id {
                return OpULessThan(bool_id, d_arg, OpCompositeExtract(u32_id, ref_value, 0));
            },
            [&]() -> void {
                // s == 0u
                IfElse([&]() -> Id { return OpIEqual(bool_id, s_arg, ConstS32(0)); },
                       [&]() -> void {
                           // ref.x = d
                           OpStore(ref, OpCompositeInsert(u32vec_ids.Get(2), d_arg, ref_value, 0));
                       },
                       [&]() -> void {
                           // s = uint(float(s) / (shadow_bias_constant +
                           // shadow_bias_linear * float(d) / float(ref.x)));
                           const Id shadow_bias_constant{GetShaderDataMember(f32_id, ConstS32(4))};
                           const Id shadow_bias_linear{GetShaderDataMember(f32_id, ConstS32(5))};
                           const Id ref_x{OpCompositeExtract(u32_id, ref_value, 0)};

                           const Id numerator{OpConvertUToF(f32_id, s_arg)};

                           // shadow_bias_constant + shadow_bias_linear * (float(d)/float(ref.x))
                           // ==
                           // fma(shadow_bias_linear, float(d)/float(ref.x), shadow_bias_constant)
                           const Id denominator{OpFma(f32_id, shadow_bias_linear,
                                                      OpFDiv(f32_id, OpConvertUToF(f32_id, d_arg),
                                                             OpConvertUToF(f32_id, ref_x)),
                                                      shadow_bias_constant)};

                           Id s{OpConvertFToU(u32_id, OpFDiv(f32_id, numerator, denominator))};

                           // ref.y = min(s, ref.y);
                           s = OpUMin(u32_id, s, OpCompositeExtract(u32_id, ref_value, 1));
                           OpStore(ref, OpCompositeInsert(u32vec_ids.Get(2), s, ref_value, 1));
                       });
            });

        OpReturnValue(EncodeShadow(OpLoad(u32vec_ids.Get(2), ref)));
        OpFunctionEnd();
    }

    // WriteShadow
    {
        const Id write_shadow_type{TypeFunction(TypeVoid(), f32_id, f32_id)};
        write_shadow_func =
            Name(OpFunction(TypeVoid(), spv::FunctionControlMask::MaskNone, write_shadow_type),
                 "WriteShadow");
        const Id depth_arg{OpFunctionParameter(f32_id)};
        const Id stencil_arg{OpFunctionParameter(f32_id)};
        AddLabel(OpLabel());
        const Id u32_ptr_id{TypePointer(spv::StorageClass::Function, u32_id)};
        const Id old{AddLocalVariable(u32_ptr_id, spv::StorageClass::Function)};
        const Id new1{AddLocalVariable(u32_ptr_id, spv::StorageClass::Function)};
        const Id old2{AddLocalVariable(u32_ptr_id, spv::StorageClass::Function)};

        const Id gl_frag_coord{OpLoad(f32vec_ids.Get(4), gl_frag_coord_id)};
        const Id gl_frag_coord_xy{
            OpVectorShuffle(f32vec_ids.Get(2), gl_frag_coord, gl_frag_coord, 0, 1)};
        const Id image_coord{OpConvertFToS(i32vec_ids.Get(2), gl_frag_coord_xy)};

        // [0.0, 1.0] -> [0x0, 0xFFFFFF]
        const Id d{OpConvertFToU(
            u32_id, OpFMul(f32_id, OpFClamp(f32_id, depth_arg, ConstF32(0.f), ConstF32(1.f)),
                           ConstF32(16777215.0f)))};
        // [0.0, 1.0] -> [0x0, 0xFF]
        const Id s{OpConvertFToU(u32_id, OpFMul(f32_id, stencil_arg, ConstF32(255.0f)))};

        const Id shadow_buffer_image{OpLoad(shadow_buffer_u32_id, shadow_buffer)};

        if (use_fragment_shader_interlock) {
            // Critical section
            OpBeginInvocationInterlockEXT();
            const Id old_shadow{OpCompositeExtract(
                u32_id, OpImageRead(u32vec_ids.Get(4), shadow_buffer_image, image_coord), 0)};
            const Id new_shadow{OpFunctionCall(u32_id, update_shadow_func, old_shadow, d, s)};
            OpImageWrite(shadow_buffer_image, image_coord, new_shadow);
            OpEndInvocationInterlockEXT();
        } else {
            OpStore(old, OpCompositeExtract(
                             u32_id,
                             OpImageRead(u32vec_ids.Get(4), shadow_buffer_image, image_coord), 0));

            const Id texel_ptr{OpImageTexelPointer(TypePointer(spv::StorageClass::Image, u32_id),
                                                   shadow_buffer, image_coord, ConstU32(0u))};

            // Atomic Compare-and-Swap loop the depth value. Image atomics return undefined values
            // in helper invocations, so do not run the loop in such cases.
            If(
                [&]() -> Id {
                    return OpLogicalNot(bool_id, OpLoad(bool_id, gl_helper_invocation_id));
                },
                [&]() -> void {
                    DoWhile(
                        [&]() -> void {
                            OpStore(old2, OpLoad(u32_id, old));
                            OpStore(new1, OpFunctionCall(u32_id, update_shadow_func,
                                                         OpLoad(u32_id, old), d, s));
                        },
                        [&]() -> Id {
                            OpStore(old, OpAtomicCompareExchange(u32_id, texel_ptr, ConstU32(1u),
                                                                 ConstU32(0u), ConstU32(0u),
                                                                 OpLoad(u32_id, new1),
                                                                 OpLoad(u32_id, old)));

                            return OpINotEqual(bool_id, OpLoad(u32_id, old), OpLoad(u32_id, old2));
                        });
                });
        }

        OpReturn();
        OpFunctionEnd();
    }
}

Id FragmentModule::EncodeShadow(Id pixel) {
    const Id d24{OpCompositeExtract(u32_id, pixel, 0)};
    const Id s8{OpCompositeExtract(u32_id, pixel, 1)};
    return OpBitFieldInsert(u32_id, s8, d24, ConstU32(8u), ConstU32(24u));
}

Id FragmentModule::DecodeShadow(Id pixel) {
    return OpCompositeConstruct(u32vec_ids.Get(2),
                                // d24
                                OpBitFieldUExtract(u32_id, pixel, ConstU32(8u), ConstU32(24u)),
                                // s8
                                OpBitFieldUExtract(u32_id, pixel, ConstU32(0u), ConstU32(8u)));
}

Id FragmentModule::CompareShadow(Id pixel, Id z) {
    const Id p{DecodeShadow(pixel)};
    const Id pixel_d24{OpCompositeExtract(u32_id, p, 0)};
    const Id pixel_s8{OpConvertUToF(f32_id, OpCompositeExtract(u32_id, p, 1))};
    const Id s8_f32{OpFMul(f32_id, pixel_s8, ConstF32(1.f / 255.f))};
    const Id d24_leq_z{OpULessThanEqual(bool_id, pixel_d24, z)};
    return OpSelect(f16_id, d24_leq_z, ConstF16(0.f), ToF16(s8_f32));
}

Id FragmentModule::SampleShadow() {
    Id texcoord0{OpLoad(f32vec_ids.Get(2), texcoord_id[0])};
    const Id texcoord0_w{OpLoad(f32_id, texcoord0_w_id)};
    if (!config.texture.shadow_texture_orthographic) {
        const Id div{OpCompositeConstruct(f32vec_ids.Get(2), texcoord0_w, texcoord0_w)};
        texcoord0 = OpFDiv(f32vec_ids.Get(2), texcoord0, div);
    }
    const Id abs_min_w{OpFMul(f32_id, OpFMin(f32_id, OpFAbs(f32_id, texcoord0_w), ConstF32(1.f)),
                              ConstF32(16777215.f))};
    const Id shadow_texture_bias{GetShaderDataMember(i32_id, ConstS32(17))};
    const Id z_i32{OpSMax(i32_id, ConstS32(0),
                          OpISub(i32_id, OpConvertFToS(i32_id, abs_min_w), shadow_texture_bias))};
    const Id z{OpBitcast(u32_id, z_i32)};

    const Id sampled_image{OpLoad(TypeSampledImage(image2d_u32_id), tex0_id)};
    const Id shadow_texture{OpImage(image2d_u32_id, sampled_image)};
    const Id px_size{OpImageQuerySizeLod(i32vec_ids.Get(2), shadow_texture, ConstS32(0))};
    const Id coord{OpFma(f32vec_ids.Get(2), OpConvertSToF(f32vec_ids.Get(2), px_size), texcoord0,
                         ConstF32(-0.5f, -0.5f))};
    const Id coord_floor{OpFloor(f32vec_ids.Get(2), coord)};
    const Id frac{ToF16(OpFSub(f32vec_ids.Get(2), coord, coord_floor), 2)};
    const Id integer{OpConvertFToS(i32vec_ids.Get(2), coord_floor)};

    const auto sample_shadow2D = [&](Id uv) -> Id {
        const Id true_label{OpLabel()};
        const Id false_label{OpLabel()};
        const Id end_label{OpLabel()};
        const Id uv_le_zero{OpSLessThan(bvec_ids.Get(2), uv, ConstS32(0, 0))};
        const Id uv_geq_size{OpSGreaterThanEqual(bvec_ids.Get(2), uv, px_size)};
        const Id cond{
            OpAny(bool_id, OpCompositeConstruct(bvec_ids.Get(4), uv_le_zero, uv_geq_size))};
        OpSelectionMerge(end_label, spv::SelectionControlMask::MaskNone);
        OpBranchConditional(cond, true_label, false_label);
        AddLabel(true_label);
        OpBranch(end_label);
        AddLabel(false_label);
        const Id px_texel{OpImageFetch(u32vec_ids.Get(4), shadow_texture, uv,
                                       spv::ImageOperandsMask::Lod, ConstS32(0))};
        const Id px_texel_x{OpCompositeExtract(u32_id, px_texel, 0)};
        const Id result{CompareShadow(px_texel_x, z)};
        OpBranch(end_label);
        AddLabel(end_label);
        return OpPhi(f16_id, ConstF16(1.f), true_label, result, false_label);
    };

    const Id s_xy{
        OpCompositeConstruct(f16vec_ids.Get(2), sample_shadow2D(integer),
                             sample_shadow2D(OpIAdd(i32vec_ids.Get(2), integer, ConstS32(1, 0))))};
    const Id s_zw{OpCompositeConstruct(
        f16vec_ids.Get(2), sample_shadow2D(OpIAdd(i32vec_ids.Get(2), integer, ConstS32(0, 1))),
        sample_shadow2D(OpIAdd(i32vec_ids.Get(2), integer, ConstS32(1, 1))))};
    const Id f_yy{OpVectorShuffle(f16vec_ids.Get(2), frac, frac, 1, 1)};
    const Id t{OpFMix(f16vec_ids.Get(2), s_xy, s_zw, f_yy)};
    const Id t_x{OpCompositeExtract(f16_id, t, 0)};
    const Id t_y{OpCompositeExtract(f16_id, t, 1)};
    const Id a_x{OpCompositeExtract(f16_id, frac, 0)};
    const Id val{OpFMix(f16_id, t_x, t_y, a_x)};
    return OpCompositeConstruct(f16vec_ids.Get(4), val, val, val, val);
}

Id FragmentModule::AppendProcTexShiftOffset(Id v, ProcTexShift mode, ProcTexClamp clamp_mode) {
    const Id offset{clamp_mode == ProcTexClamp::MirroredRepeat ? ConstF16(1.f) : ConstF16(0.5f)};
    const Id v_i32{OpConvertFToS(i32_id, v)};

    const auto shift = [&](bool even) -> Id {
        const Id temp1{
            OpSDiv(i32_id, even ? OpIAdd(i32_id, v_i32, ConstS32(1)) : v_i32, ConstS32(2))};
        const Id temp2{OpConvertSToF(f16_id, OpSMod(i32_id, temp1, ConstS32(2)))};
        return OpFMul(f16_id, offset, temp2);
    };

    switch (mode) {
    case ProcTexShift::None:
        return ConstF16(0.f);
    case ProcTexShift::Odd:
        return shift(false);
    case ProcTexShift::Even:
        return shift(true);
    default:
        LOG_CRITICAL(Render, "Unknown shift mode {}", mode);
        return ConstF16(0.f);
    }
}

Id FragmentModule::AppendProcTexClamp(Id var, ProcTexClamp mode) {
    const Id zero{ConstF16(0.f)};
    const Id one{ConstF16(1.f)};

    const auto mirrored_repeat = [&]() -> Id {
        const Id fract{OpFract(f16_id, var)};
        const Id cond{OpIEqual(bool_id, OpSMod(i32_id, OpConvertFToS(i32_id, var), ConstS32(2)),
                               ConstS32(0))};
        return OpSelect(f16_id, cond, fract, OpFSub(f16_id, one, fract));
    };

    switch (mode) {
    case ProcTexClamp::ToZero:
        return OpSelect(f16_id, OpFOrdGreaterThan(bool_id, var, one), zero, var);
    case ProcTexClamp::ToEdge:
        return OpFMin(f16_id, var, one);
    case ProcTexClamp::SymmetricalRepeat:
        return OpFract(f16_id, var);
    case ProcTexClamp::MirroredRepeat:
        return mirrored_repeat();
    case ProcTexClamp::Pulse:
        return OpSelect(f16_id, OpFOrdGreaterThan(bool_id, var, ConstF16(0.5f)), one, zero);
    default:
        LOG_CRITICAL(Render, "Unknown clamp mode {}", mode);
        return OpFMin(f16_id, var, one);
    }
}

Id FragmentModule::AppendProcTexCombineAndMap(ProcTexCombiner combiner, Id u, Id v, Id offset) {
    const auto combined = [&]() -> Id {
        const Id u2v2{OpFma(f16_id, u, u, OpFMul(f16_id, v, v))};
        switch (combiner) {
        case ProcTexCombiner::U:
            return u;
        case ProcTexCombiner::U2:
            return OpFMul(f16_id, u, u);
        case TexturingRegs::ProcTexCombiner::V:
            return v;
        case TexturingRegs::ProcTexCombiner::V2:
            return OpFMul(f16_id, v, v);
        case TexturingRegs::ProcTexCombiner::Add:
            return OpFMul(f16_id, OpFAdd(f16_id, u, v), ConstF16(0.5f));
        case TexturingRegs::ProcTexCombiner::Add2:
            return OpFMul(f16_id, u2v2, ConstF16(0.5f));
        case TexturingRegs::ProcTexCombiner::SqrtAdd2:
            return OpFMin(f16_id, OpSqrt(f16_id, u2v2), ConstF16(1.f));
        case TexturingRegs::ProcTexCombiner::Min:
            return OpFMin(f16_id, u, v);
        case TexturingRegs::ProcTexCombiner::Max:
            return OpFMax(f16_id, u, v);
        case TexturingRegs::ProcTexCombiner::RMax: {
            const Id r{OpFma(f16_id, OpFAdd(f16_id, u, v), ConstF16(0.5f), OpSqrt(f16_id, u2v2))};
            return OpFMin(f16_id, OpFMul(f16_id, r, ConstF16(0.5f)), ConstF16(1.f));
        }
        default:
            LOG_CRITICAL(Render, "Unknown combiner {}", combiner);
            return ConstF16(0.f);
        }
    }();

    return ProcTexLookupLUT(offset, combined);
}

void FragmentModule::DefineTexSampler(u32 texture_unit) {
    const Id func_type{TypeFunction(f16vec_ids.Get(4))};
    sample_tex_unit_func[texture_unit] =
        Name(OpFunction(f16vec_ids.Get(4), spv::FunctionControlMask::MaskNone, func_type),
             fmt::format("sample_tex_unit_{}", texture_unit));
    AddLabel(OpLabel());

    const Id zero_vec{ConstF16(0.f, 0.f, 0.f, 0.f)};

    if (texture_unit == 0 &&
        config.texture.texture0_type == TexturingRegs::TextureConfig::Disabled) {
        OpReturnValue(zero_vec);
        OpFunctionEnd();
        return;
    }

    if (texture_unit == 3) {
        if (config.proctex.enable) {
            OpReturnValue(ProcTexSampler());
        } else {
            OpReturnValue(zero_vec);
        }
        OpFunctionEnd();
        return;
    }

    const Id border_label{OpLabel()};
    const Id not_border_label{OpLabel()};

    u32 texcoord_num = texture_unit == 2 && config.texture.texture2_use_coord1 ? 1 : texture_unit;
    const Id texcoord{OpLoad(f32vec_ids.Get(2), texcoord_id[texcoord_num])};

    const Pica::Shader::TextureBorder& texture_border_color =
        config.texture.texture_border_color[texture_unit];
    if (texture_border_color.enable_s || texture_border_color.enable_t) {
        const Id texcoord_s{OpCompositeExtract(f32_id, texcoord, 0)};
        const Id texcoord_t{OpCompositeExtract(f32_id, texcoord, 1)};

        const Id s_lt_zero{OpFOrdLessThan(bool_id, texcoord_s, ConstF32(0.0f))};
        const Id s_gt_one{OpFOrdGreaterThan(bool_id, texcoord_s, ConstF32(1.0f))};
        const Id t_lt_zero{OpFOrdLessThan(bool_id, texcoord_t, ConstF32(0.0f))};
        const Id t_gt_one{OpFOrdGreaterThan(bool_id, texcoord_t, ConstF32(1.0f))};

        Id cond{};
        if (texture_border_color.enable_s && texture_border_color.enable_t) {
            cond = OpAny(bool_id, OpCompositeConstruct(bvec_ids.Get(4), s_lt_zero, s_gt_one,
                                                       t_lt_zero, t_gt_one));
        } else if (texture_border_color.enable_s) {
            cond = OpAny(bool_id, OpCompositeConstruct(bvec_ids.Get(2), s_lt_zero, s_gt_one));
        } else if (texture_border_color.enable_t) {
            cond = OpAny(bool_id, OpCompositeConstruct(bvec_ids.Get(2), t_lt_zero, t_gt_one));
        }

        OpSelectionMerge(not_border_label, spv::SelectionControlMask::MaskNone);
        OpBranchConditional(cond, border_label, not_border_label);

        AddLabel(border_label);
        const Id border_color{
            ToF16(GetShaderDataMember(f32vec_ids.Get(4), ConstS32(28), ConstU32(texture_unit)), 4)};
        OpReturnValue(border_color);

        AddLabel(not_border_label);
    }

    // PICA's LOD formula for 2D textures.
    // This LOD formula is the same as the LOD lower limit defined in OpenGL.
    // f(x, y) >= max{m_u, m_v, m_w}
    // (See OpenGL 4.6 spec, 8.14.1 - Scale Factor and Level-of-Detail)
    const auto sample_lod = [&](Id tex_id) {
        const Id sampled_image{OpLoad(TypeSampledImage(image2d_id), tex_id)};
        const Id tex_image{OpImage(image2d_id, sampled_image)};
        const Id tex_size{OpImageQuerySizeLod(i32vec_ids.Get(2), tex_image, ConstS32(0))};
        const Id coord{
            OpFMul(f32vec_ids.Get(2), texcoord, OpConvertSToF(f32vec_ids.Get(2), tex_size))};
        const Id abs_dfdx_coord{
            OpFAbs(f16vec_ids.Get(2), ToF16(OpDPdx(f32vec_ids.Get(2), coord), 2))};
        const Id abs_dfdy_coord{
            OpFAbs(f16vec_ids.Get(2), ToF16(OpDPdy(f32vec_ids.Get(2), coord), 2))};
        const Id d{OpFMax(f16vec_ids.Get(2), abs_dfdx_coord, abs_dfdy_coord)};
        const Id dx_dy_max{
            OpFMax(f16_id, OpCompositeExtract(f16_id, d, 0), OpCompositeExtract(f16_id, d, 1))};
        const Id lod{OpLog2(f16_id, dx_dy_max)};
        const Id lod_bias{ToF16(GetShaderDataMember(f32_id, ConstS32(27), ConstU32(texture_unit)))};
        const Id biased_lod{OpFAdd(f16_id, lod, lod_bias)};
        return ToF16(OpImageSampleExplicitLod(f32vec_ids.Get(4), sampled_image, texcoord,
                                              spv::ImageOperandsMask::Lod, ToF32(biased_lod)),
                     4);
    };

    const auto sample_3d = [&](Id tex_id, bool projection) {
        const Id image_type = !projection ? image_cube_id : image2d_id;
        const Id sampled_image{OpLoad(TypeSampledImage(image_type), tex_id)};
        const Id texcoord0_w{OpLoad(f32_id, texcoord0_w_id)};
        const Id coord{OpCompositeConstruct(f32vec_ids.Get(3),
                                            OpCompositeExtract(f32_id, texcoord, 0),
                                            OpCompositeExtract(f32_id, texcoord, 1), texcoord0_w)};
        if (projection) {
            return ToF16(OpImageSampleProjImplicitLod(f32vec_ids.Get(4), sampled_image, coord), 4);
        } else {
            return ToF16(OpImageSampleImplicitLod(f32vec_ids.Get(4), sampled_image, coord), 4);
        }
    };

    Id ret_val{void_id};
    switch (texture_unit) {
    case 0:
        // Only unit 0 respects the texturing type
        switch (config.texture.texture0_type) {
        case Pica::TexturingRegs::TextureConfig::Texture2D:
            ret_val = sample_lod(tex0_id);
            break;
        case Pica::TexturingRegs::TextureConfig::Projection2D:
            ret_val = sample_3d(tex0_id, true);
            break;
        case Pica::TexturingRegs::TextureConfig::TextureCube:
            ret_val = sample_3d(tex0_id, false);
            break;
        case Pica::TexturingRegs::TextureConfig::Shadow2D:
            ret_val = SampleShadow();
            // case Pica::TexturingRegs::TextureConfig::ShadowCube:
            // return "shadowTextureCube(texcoord0, texcoord0_w)";
            break;
        default:
            LOG_CRITICAL(Render, "Unhandled texture type {:x}",
                         config.texture.texture0_type.Value());
            UNIMPLEMENTED();
            ret_val = zero_vec;
            break;
        }
        break;
    case 1:
        ret_val = sample_lod(tex1_id);
        break;
    case 2:
        ret_val = sample_lod(tex2_id);
        break;
    default:
        UNREACHABLE();
        break;
    }

    OpReturnValue(ret_val);
    OpFunctionEnd();
}

Id FragmentModule::ProcTexSampler() {
    // Define noise tables at the beginning of the function
    if (config.proctex.noise_enable) {
        noise1d_table =
            Name(DefineVar<false>(TypeArray(i32_id, ConstU32(16u)), spv::StorageClass::Function),
                 "noise1d_table");
        noise2d_table =
            Name(DefineVar<false>(TypeArray(i32_id, ConstU32(16u)), spv::StorageClass::Function),
                 "noise2d_table");
    }
    lut_offsets =
        Name(DefineVar<false>(TypeArray(i32_id, ConstU32(8u)), spv::StorageClass::Function),
             "lut_offsets");

    Id uv_f32{};
    if (config.proctex.coord < 3) {
        const Id texcoord{OpLoad(f32vec_ids.Get(2), texcoord_id[config.proctex.coord.Value()])};
        uv_f32 = OpFAbs(f32vec_ids.Get(2), texcoord);
    } else {
        LOG_CRITICAL(Render, "Unexpected proctex.coord >= 3");
        uv_f32 = OpFAbs(f32vec_ids.Get(2), OpLoad(f32vec_ids.Get(2), texcoord_id[0]));
    }
    Id uv_f16{ToF16(uv_f32, 2)};

    // This LOD formula is the same as the LOD upper limit defined in OpenGL.
    // f(x, y) <= m_u + m_v + m_w
    // (See OpenGL 4.6 spec, 8.14.1 - Scale Factor and Level-of-Detail)
    // Note: this is different from the one normal 2D textures use.
    const Id uv_1{OpFAbs(f16vec_ids.Get(2), ToF16(OpDPdx(f32vec_ids.Get(2), uv_f32), 2))};
    const Id uv_2{OpFAbs(f16vec_ids.Get(2), ToF16(OpDPdy(f32vec_ids.Get(2), uv_f32), 2))};
    const Id duv{OpFMax(f16vec_ids.Get(2), uv_1, uv_2)};

    // unlike normal texture, the bias is inside the log2
    const Id proctex_bias{ToF16(GetShaderDataMember(f32_id, ConstS32(16)))};
    const Id bias{
        OpFMul(f16_id, ConstF16(static_cast<f32>(config.proctex.lut_width)), proctex_bias)};
    const Id duv_xy{
        OpFAdd(f16_id, OpCompositeExtract(f16_id, duv, 0), OpCompositeExtract(f16_id, duv, 1))};

    Id lod{OpLog2(f16_id, OpFMul(f16_id, OpFAbs(f16_id, bias), duv_xy))};
    lod = OpSelect(f16_id, OpFOrdEqual(bool_id, proctex_bias, ConstF16(0.f)), ConstF16(0.f), lod);
    lod =
        OpFClamp(f16_id, lod, ConstF16(std::max(0.0f, static_cast<float>(config.proctex.lod_min))),
                 ConstF16(std::min(7.0f, static_cast<float>(config.proctex.lod_max))));

    // Get shift offset before noise generation
    const Id u_shift{AppendProcTexShiftOffset(OpCompositeExtract(f16_id, uv_f16, 1),
                                              config.proctex.u_shift, config.proctex.u_clamp)};
    const Id v_shift{AppendProcTexShiftOffset(OpCompositeExtract(f16_id, uv_f16, 0),
                                              config.proctex.v_shift, config.proctex.v_clamp)};

    // Generate noise
    if (config.proctex.noise_enable) {
        const Id proctex_noise_a{ToF16(GetShaderDataMember(f32vec_ids.Get(2), ConstS32(21)), 2)};
        const Id noise_coef{ProcTexNoiseCoef(uv_f16)};
        uv_f16 = OpFAdd(f16vec_ids.Get(2), uv_f16,
                        OpVectorTimesScalar(f16vec_ids.Get(2), proctex_noise_a, noise_coef));
        uv_f16 = OpFAbs(f16vec_ids.Get(2), uv_f16);
    }

    // Shift
    Id u{OpFAdd(f16_id, OpCompositeExtract(f16_id, uv_f16, 0), u_shift)};
    Id v{OpFAdd(f16_id, OpCompositeExtract(f16_id, uv_f16, 1), v_shift)};

    // Clamp
    u = AppendProcTexClamp(u, config.proctex.u_clamp);
    v = AppendProcTexClamp(v, config.proctex.v_clamp);

    // Combine and map
    const Id proctex_color_map_offset{GetShaderDataMember(i32_id, ConstS32(12))};
    const Id lut_coord{
        AppendProcTexCombineAndMap(config.proctex.color_combiner, u, v, proctex_color_map_offset)};

    Id final_color{};
    switch (config.proctex.lut_filter) {
    case ProcTexFilter::Linear:
    case ProcTexFilter::Nearest: {
        final_color = SampleProcTexColor(lut_coord, ConstS32(0));
        break;
    }
    case ProcTexFilter::NearestMipmapNearest:
    case ProcTexFilter::LinearMipmapNearest: {
        final_color = SampleProcTexColor(lut_coord, OpConvertFToS(i32_id, OpRound(f16_id, lod)));
        break;
    }
    case ProcTexFilter::NearestMipmapLinear:
    case ProcTexFilter::LinearMipmapLinear: {
        const Id lod_i{OpConvertFToS(i32_id, lod)};
        const Id lod_f{OpFract(f16_id, lod)};
        const Id color1{SampleProcTexColor(lut_coord, lod_i)};
        const Id color2{SampleProcTexColor(lut_coord, OpIAdd(i32_id, lod_i, ConstS32(1)))};
        final_color = OpFMix(f16vec_ids.Get(4), color1, color2, lod_f);
        break;
    }
    }

    if (config.proctex.separate_alpha) {
        const Id proctex_alpha_map_offset{GetShaderDataMember(i32_id, ConstS32(13))};
        const Id final_alpha{AppendProcTexCombineAndMap(config.proctex.alpha_combiner, u, v,
                                                        proctex_alpha_map_offset)};
        final_color = OpCompositeInsert(f16vec_ids.Get(4), final_alpha, final_color, 3);
    }

    return final_color;
}

Id FragmentModule::TruncateColor(Id color) {
    const auto factors = config.framebuffer.GetColorTruncation();
    const Id vec4_id{f32vec_ids.Get(4)};
    const auto vec4 = [this](const std::array<u32, 4>& v) {
        return ConstF32(static_cast<f32>(v[0]), static_cast<f32>(v[1]), static_cast<f32>(v[2]),
                        static_cast<f32>(v[3]));
    };
    // Quirk: On hardware, the color is truncated to the bit depth of the color buffer, while host
    // GPUs may round it. The truncated value is written with the high bits repeated to the new low
    // bits (10111 -> 10111101, 1100 -> 11001100). We cannot turn off the rounding on host GPUs, so
    // instead we do the truncation manually so that when the host does the rounding, it has no
    // effect and we get the color we would have gotten on the PICA.
    const Id color_8bit{OpRound(vec4_id, OpVectorTimesScalar(vec4_id, color, ConstF32(255.f)))};
    const Id field{OpFloor(vec4_id, OpFDiv(vec4_id, color_8bit, vec4(factors.divisor)))};
    const Id low_bits{OpFloor(vec4_id, OpFDiv(vec4_id, field, vec4(factors.low_divisor)))};
    const Id repeated{OpFAdd(vec4_id, OpFMul(vec4_id, field, vec4(factors.multiplier)), low_bits)};
    return OpVectorTimesScalar(vec4_id, repeated, ConstF32(1.f / 255.f));
}

Id FragmentModule::Byteround(Id variable_id, u32 size) {
    if (use_float16) {
        if (size > 1) {
            const Id scaled_vec_id{
                OpVectorTimesScalar(f16vec_ids.Get(size), variable_id, ConstF16(255.f))};
            const Id rounded_id{OpRound(f16vec_ids.Get(size), scaled_vec_id)};
            return OpVectorTimesScalar(f16vec_ids.Get(size), rounded_id, ConstF16(1.f / 255.f));
        } else {
            const Id rounded_id{OpRound(f16_id, OpFMul(f16_id, variable_id, ConstF16(255.f)))};
            return OpFMul(f16_id, rounded_id, ConstF16(1.f / 255.f));
        }
    }
    if (size > 1) {
        const Id scaled_vec_id{
            OpVectorTimesScalar(f32vec_ids.Get(size), variable_id, ConstF32(255.f))};
        const Id rounded_id{OpRound(f32vec_ids.Get(size), scaled_vec_id)};
        return OpVectorTimesScalar(f32vec_ids.Get(size), rounded_id, ConstF32(1.f / 255.f));
    } else {
        const Id rounded_id{OpRound(f32_id, OpFMul(f32_id, variable_id, ConstF32(255.f)))};
        return OpFMul(f32_id, rounded_id, ConstF32(1.f / 255.f));
    }
}

Id FragmentModule::ProcTexLookupLUT(Id offset, Id coord) {
    coord = OpFMul(f16_id, coord, ConstF16(128.f));
    const Id index_i{OpFClamp(f16_id, OpFloor(f16_id, coord), ConstF16(0.f), ConstF16(127.0f))};
    const Id index_f{OpFSub(f16_id, coord, index_i)};
    const Id p{OpIAdd(i32_id, OpConvertFToS(i32_id, index_i), offset)};
    if (!Sirit::ValidId(texture_buffer_lut_rg)) {
        texture_buffer_lut_rg = OpLoad(image_buffer_id, texture_buffer_lut_rg_id);
    }
    const Id entry{ToF16(OpImageFetch(f32vec_ids.Get(4), texture_buffer_lut_rg, p), 4)};
    const Id entry_r{OpCompositeExtract(f16_id, entry, 0)};
    const Id entry_g{OpCompositeExtract(f16_id, entry, 1)};
    return OpFClamp(f16_id, OpFma(f16_id, entry_g, index_f, entry_r), ConstF16(0.f), ConstF16(1.f));
};

Id FragmentModule::ProcTexNoiseCoef(Id x) {
    // Noise utility
    const auto proctex_noise_rand1D = [&](Id v) -> Id {
        InitTableS32(noise1d_table, 0, 4, 10, 8, 4, 9, 7, 12, 5, 15, 13, 14, 11, 15, 2, 11);
        const Id table_ptr{TypePointer(spv::StorageClass::Function, i32_id)};
        const Id left_tmp{OpIAdd(i32_id, OpSMod(i32_id, v, ConstS32(9)), ConstS32(2))};
        const Id left{OpBitwiseAnd(i32_id, OpIMul(i32_id, left_tmp, ConstS32(3)), ConstS32(0xF))};
        const Id table_index{OpBitwiseAnd(i32_id, OpSDiv(i32_id, v, ConstS32(9)), ConstS32(0xF))};
        const Id table_value{OpLoad(i32_id, OpAccessChain(table_ptr, noise1d_table, table_index))};
        return OpBitwiseXor(i32_id, left, table_value);
    };

    const auto proctex_noise_rand2D = [&](Id point) -> Id {
        InitTableS32(noise2d_table, 10, 2, 15, 8, 0, 7, 4, 5, 5, 13, 2, 6, 13, 9, 3, 14);
        const Id table_ptr{TypePointer(spv::StorageClass::Function, i32_id)};
        const Id point_x{OpConvertFToS(i32_id, OpCompositeExtract(f16_id, point, 0))};
        const Id point_y{OpConvertFToS(i32_id, OpCompositeExtract(f16_id, point, 1))};
        const Id u2{proctex_noise_rand1D(point_x)};
        const Id cond{OpIEqual(bool_id, OpBitwiseAnd(i32_id, u2, ConstS32(3)), ConstS32(1))};
        const Id table_value{OpLoad(i32_id, OpAccessChain(table_ptr, noise2d_table, u2))};
        Id v2{proctex_noise_rand1D(point_y)};
        v2 = OpIAdd(i32_id, v2, OpSelect(i32_id, cond, ConstS32(4), ConstS32(0)));
        v2 = OpBitwiseXor(i32_id, v2,
                          OpIMul(i32_id, OpBitwiseAnd(i32_id, u2, ConstS32(1)), ConstS32(6)));
        v2 = OpIAdd(i32_id, v2, OpIAdd(i32_id, u2, ConstS32(10)));
        v2 = OpBitwiseAnd(i32_id, v2, ConstS32(0xF));
        v2 = OpBitwiseXor(i32_id, v2, table_value);
        return OpFma(f16_id, OpConvertSToF(f16_id, v2), ConstF16(2.f / 15.f), ConstF16(-1.f));
    };

    const Id proctex_noise_f{ToF16(GetShaderDataMember(f32vec_ids.Get(2), ConstS32(20)), 2)};
    const Id proctex_noise_p{ToF16(GetShaderDataMember(f32vec_ids.Get(2), ConstS32(22)), 2)};
    const Id grid{OpFMul(f16vec_ids.Get(2),
                         OpVectorTimesScalar(f16vec_ids.Get(2), proctex_noise_f, ConstF16(9.f)),
                         OpFAbs(f16vec_ids.Get(2), OpFAdd(f16vec_ids.Get(2), x, proctex_noise_p)))};
    const Id point{OpFloor(f16vec_ids.Get(2), grid)};
    const Id frac{OpFSub(f16vec_ids.Get(2), grid, point)};
    const Id frac_x{OpCompositeExtract(f16_id, frac, 0)};
    const Id frac_y{OpCompositeExtract(f16_id, frac, 1)};
    const Id frac_x_y{OpFAdd(f16_id, frac_x, frac_y)};
    const Id g0{OpFMul(f16_id, proctex_noise_rand2D(point), frac_x_y)};
    const Id frac_x_y_min_one{OpFSub(f16_id, frac_x_y, ConstF16(1.f))};
    const Id g1{OpFMul(f16_id,
                       proctex_noise_rand2D(OpFAdd(f16vec_ids.Get(2), point, ConstF16(1.f, 0.f))),
                       frac_x_y_min_one)};
    const Id g2{OpFMul(f16_id,
                       proctex_noise_rand2D(OpFAdd(f16vec_ids.Get(2), point, ConstF16(0.f, 1.f))),
                       frac_x_y_min_one)};
    const Id frac_x_y_min_two{OpFSub(f16_id, frac_x_y, ConstF16(2.f))};
    const Id g3{OpFMul(f16_id,
                       proctex_noise_rand2D(OpFAdd(f16vec_ids.Get(2), point, ConstF16(1.f, 1.f))),
                       frac_x_y_min_two)};
    const Id proctex_noise_lut_offset{GetShaderDataMember(i32_id, ConstS32(11))};
    const Id x_noise{ProcTexLookupLUT(proctex_noise_lut_offset, frac_x)};
    const Id y_noise{ProcTexLookupLUT(proctex_noise_lut_offset, frac_y)};
    const Id x0{OpFMix(f16_id, g0, g1, x_noise)};
    const Id x1{OpFMix(f16_id, g2, g3, x_noise)};
    return OpFMix(f16_id, x0, x1, y_noise);
}

Id FragmentModule::SampleProcTexColor(Id lut_coord, Id level) {
    const Id lut_width{OpShiftRightArithmetic(i32_id, ConstS32(config.proctex.lut_width), level)};
    const Id lut_ptr{TypePointer(spv::StorageClass::Function, i32_id)};
    // Offsets for level 4-7 seem to be hardcoded
    InitTableS32(lut_offsets, config.proctex.lut_offset0, config.proctex.lut_offset1,
                 config.proctex.lut_offset2, config.proctex.lut_offset3, 0xF0, 0xF8, 0xFC, 0xFE);
    const Id lut_offset{OpLoad(i32_id, OpAccessChain(lut_ptr, lut_offsets, level))};
    // For the color lut, coord=0.0 is lut[offset] and coord=1.0 is lut[offset+width-1]
    lut_coord =
        OpFMul(f16_id, lut_coord, OpConvertSToF(f16_id, OpISub(i32_id, lut_width, ConstS32(1))));

    if (!Sirit::ValidId(texture_buffer_lut_rgba)) {
        texture_buffer_lut_rgba = OpLoad(image_buffer_id, texture_buffer_lut_rgba_id);
    }

    const Id proctex_lut_offset{GetShaderDataMember(i32_id, ConstS32(14))};

    switch (config.proctex.lut_filter) {
    case ProcTexFilter::Linear:
    case ProcTexFilter::LinearMipmapLinear:
    case ProcTexFilter::LinearMipmapNearest: {
        const Id lut_index_i{OpIAdd(i32_id, OpConvertFToS(i32_id, lut_coord), lut_offset)};
        const Id lut_index_f{OpFract(f16_id, lut_coord)};
        const Id proctex_diff_lut_offset{GetShaderDataMember(i32_id, ConstS32(15))};
        const Id p1{OpIAdd(i32_id, lut_index_i, proctex_lut_offset)};
        const Id p2{OpIAdd(i32_id, lut_index_i, proctex_diff_lut_offset)};
        const Id texel1{ToF16(OpImageFetch(f32vec_ids.Get(4), texture_buffer_lut_rgba, p1), 4)};
        const Id texel2{ToF16(OpImageFetch(f32vec_ids.Get(4), texture_buffer_lut_rgba, p2), 4)};
        return OpFAdd(f16vec_ids.Get(4), texel1,
                      OpVectorTimesScalar(f16vec_ids.Get(4), texel2, lut_index_f));
    }
    case ProcTexFilter::Nearest:
    case ProcTexFilter::NearestMipmapLinear:
    case ProcTexFilter::NearestMipmapNearest: {
        lut_coord = OpFAdd(f16_id, lut_coord, OpConvertSToF(f16_id, lut_offset));
        const Id lut_coord_rounded{OpConvertFToS(i32_id, OpRound(f16_id, lut_coord))};
        const Id p{OpIAdd(i32_id, lut_coord_rounded, proctex_lut_offset)};
        return ToF16(OpImageFetch(f32vec_ids.Get(4), texture_buffer_lut_rgba, p), 4);
    }
    }

    return Id{};
}

Id FragmentModule::LookupLightingLUT(Id lut_index, Id index, Id delta) {
    // Only load the texture buffer lut once
    if (!Sirit::ValidId(texture_buffer_lut_lf)) {
        texture_buffer_lut_lf = OpLoad(image_buffer_id, texture_buffer_lut_lf_id);
    }

    const Id lut_index_x{OpShiftRightArithmetic(i32_id, lut_index, ConstS32(2))};
    const Id lut_index_y{OpBitwiseAnd(i32_id, lut_index, ConstS32(3))};
    const Id lut_offset{GetShaderDataMember(i32_id, ConstS32(18), lut_index_x, lut_index_y)};
    const Id coord{OpIAdd(i32_id, lut_offset, index)};
    const Id entry{ToF16(OpImageFetch(f32vec_ids.Get(4), texture_buffer_lut_lf, coord), 4)};
    const Id entry_r{OpCompositeExtract(f16_id, entry, 0)};
    const Id entry_g{OpCompositeExtract(f16_id, entry, 1)};
    return OpFma(f16_id, entry_g, delta, entry_r);
}

Id FragmentModule::GetSource(TevStageConfig::Source source, s32 index) {
    using Source = TevStageConfig::Source;
    switch (source) {
    case Source::PrimaryColor:
        return rounded_primary_color;
    case Source::PrimaryFragmentColor:
        return primary_fragment_color;
    case Source::SecondaryFragmentColor:
        return secondary_fragment_color;
    case Source::Texture0:
        return OpFunctionCall(f16vec_ids.Get(4), sample_tex_unit_func[0]);
    case Source::Texture1:
        return OpFunctionCall(f16vec_ids.Get(4), sample_tex_unit_func[1]);
    case Source::Texture2:
        return OpFunctionCall(f16vec_ids.Get(4), sample_tex_unit_func[2]);
    case Source::Texture3:
        return OpFunctionCall(f16vec_ids.Get(4), sample_tex_unit_func[3]);
    case Source::PreviousBuffer:
        return combiner_buffer;
    case Source::Constant:
        return ToF16(GetShaderDataMember(f32vec_ids.Get(4), ConstS32(25), ConstS32(index)), 4);
    case Source::Previous:
        return combiner_output;
    default:
        LOG_CRITICAL(Render, "Unknown source op {}", source);
        return ConstF16(0.f, 0.f, 0.f, 0.f);
    }
}

Id FragmentModule::AppendColorModifier(TevStageConfig::ColorModifier modifier,
                                       TevStageConfig::Source source, s32 index) {
    using Source = TevStageConfig::Source;
    using ColorModifier = TevStageConfig::ColorModifier;
    const TexturingRegs::TevStageConfig stage = config.texture.tev_stages[index];
    const bool force_source3 = index == 0 && source == Source::Previous;
    const Id source_color{GetSource(force_source3 ? stage.color_source3.Value() : source, index)};
    const Id one_vec{ConstF16(1.f, 1.f, 1.f)};

    const auto shuffle = [&](s32 r, s32 g, s32 b) -> Id {
        return OpVectorShuffle(f16vec_ids.Get(3), source_color, source_color, r, g, b);
    };

    switch (modifier) {
    case ColorModifier::SourceColor:
        return shuffle(0, 1, 2);
    case ColorModifier::OneMinusSourceColor:
        return OpFSub(f16vec_ids.Get(3), one_vec, shuffle(0, 1, 2));
    case ColorModifier::SourceRed:
        return shuffle(0, 0, 0);
    case ColorModifier::OneMinusSourceRed:
        return OpFSub(f16vec_ids.Get(3), one_vec, shuffle(0, 0, 0));
    case ColorModifier::SourceGreen:
        return shuffle(1, 1, 1);
    case ColorModifier::OneMinusSourceGreen:
        return OpFSub(f16vec_ids.Get(3), one_vec, shuffle(1, 1, 1));
    case ColorModifier::SourceBlue:
        return shuffle(2, 2, 2);
    case ColorModifier::OneMinusSourceBlue:
        return OpFSub(f16vec_ids.Get(3), one_vec, shuffle(2, 2, 2));
    case ColorModifier::SourceAlpha:
        return shuffle(3, 3, 3);
    case ColorModifier::OneMinusSourceAlpha:
        return OpFSub(f16vec_ids.Get(3), one_vec, shuffle(3, 3, 3));
    default:
        LOG_CRITICAL(Render, "Unknown color modifier op {}", modifier);
        return one_vec;
    }
}

Id FragmentModule::AppendAlphaModifier(TevStageConfig::AlphaModifier modifier,
                                       TevStageConfig::Source source, s32 index) {
    using Source = TevStageConfig::Source;
    using AlphaModifier = TevStageConfig::AlphaModifier;
    const TexturingRegs::TevStageConfig stage = config.texture.tev_stages[index];
    const bool force_source3 = index == 0 && source == Source::Previous;
    const Id source_alpha{GetSource(force_source3 ? stage.alpha_source3.Value() : source, index)};
    const Id one_f16{ConstF16(1.f)};

    const auto component = [&](s32 c) -> Id { return OpCompositeExtract(f16_id, source_alpha, c); };

    switch (modifier) {
    case AlphaModifier::SourceAlpha:
        return component(3);
    case AlphaModifier::OneMinusSourceAlpha:
        return OpFSub(f16_id, one_f16, component(3));
    case AlphaModifier::SourceRed:
        return component(0);
    case AlphaModifier::OneMinusSourceRed:
        return OpFSub(f16_id, one_f16, component(0));
    case AlphaModifier::SourceGreen:
        return component(1);
    case AlphaModifier::OneMinusSourceGreen:
        return OpFSub(f16_id, one_f16, component(1));
    case AlphaModifier::SourceBlue:
        return component(2);
    case AlphaModifier::OneMinusSourceBlue:
        return OpFSub(f16_id, one_f16, component(2));
    default:
        LOG_CRITICAL(Render, "Unknown alpha modifier op {}", modifier);
        return one_f16;
    }
}

Id FragmentModule::AppendColorCombiner(Pica::TexturingRegs::TevStageConfig::Operation operation) {
    using Operation = TevStageConfig::Operation;
    const Id half_vec{ConstF16(0.5f, 0.5f, 0.5f)};
    const Id one_vec{ConstF16(1.f, 1.f, 1.f)};
    const Id zero_vec{ConstF16(0.f, 0.f, 0.f)};
    Id color{};

    switch (operation) {
    case Operation::Replace:
        color = color_results_1;
        break;
    case Operation::Modulate:
        color = OpFMul(f16vec_ids.Get(3), color_results_1, color_results_2);
        break;
    case Operation::Add:
        color = OpFAdd(f16vec_ids.Get(3), color_results_1, color_results_2);
        break;
    case Operation::AddSigned:
        color = OpFSub(f16vec_ids.Get(3),
                       OpFAdd(f16vec_ids.Get(3), color_results_1, color_results_2), half_vec);
        break;
    case Operation::Lerp:
        color = OpFMix(f16vec_ids.Get(3), color_results_2, color_results_1, color_results_3);
        break;
    case Operation::Subtract:
        color = OpFSub(f16vec_ids.Get(3), color_results_1, color_results_2);
        break;
    case Operation::MultiplyThenAdd:
        color = OpFma(f16vec_ids.Get(3), color_results_1, color_results_2, color_results_3);
        break;
    case Operation::AddThenMultiply:
        color = OpFMin(f16vec_ids.Get(3),
                       OpFAdd(f16vec_ids.Get(3), color_results_1, color_results_2), one_vec);
        color = OpFMul(f16vec_ids.Get(3), color, color_results_3);
        break;
    case Operation::Dot3_RGB:
    case Operation::Dot3_RGBA:
        color = OpDot(f16_id, OpFSub(f16vec_ids.Get(3), color_results_1, half_vec),
                      OpFSub(f16vec_ids.Get(3), color_results_2, half_vec));
        color = OpFMul(f16_id, color, ConstF16(4.f));
        color = OpCompositeConstruct(f16vec_ids.Get(3), color, color, color);
        break;
    default:
        color = zero_vec;
        LOG_CRITICAL(Render, "Unknown color combiner operation: {}", operation);
        break;
    }

    // Clamp result to 0.0, 1.0
    return OpFClamp(f16vec_ids.Get(3), color, zero_vec, one_vec);
}

Id FragmentModule::AppendAlphaCombiner(TevStageConfig::Operation operation) {
    using Operation = TevStageConfig::Operation;
    Id color{};

    switch (operation) {
    case Operation::Replace:
        color = alpha_results_1;
        break;
    case Operation::Modulate:
        color = OpFMul(f16_id, alpha_results_1, alpha_results_2);
        break;
    case Operation::Add:
        color = OpFAdd(f16_id, alpha_results_1, alpha_results_2);
        break;
    case Operation::AddSigned:
        color = OpFSub(f16_id, OpFAdd(f16_id, alpha_results_1, alpha_results_2), ConstF16(0.5f));
        break;
    case Operation::Lerp:
        color = OpFMix(f16_id, alpha_results_2, alpha_results_1, alpha_results_3);
        break;
    case Operation::Subtract:
        color = OpFSub(f16_id, alpha_results_1, alpha_results_2);
        break;
    case Operation::MultiplyThenAdd:
        color = OpFma(f16_id, alpha_results_1, alpha_results_2, alpha_results_3);
        break;
    case Operation::AddThenMultiply:
        color = OpFMin(f16_id, OpFAdd(f16_id, alpha_results_1, alpha_results_2), ConstF16(1.f));
        color = OpFMul(f16_id, color, alpha_results_3);
        break;
    default:
        color = ConstF16(0.f);
        LOG_CRITICAL(Render, "Unknown alpha combiner operation: {}", operation);
        break;
    }

    return OpFClamp(f16_id, color, ConstF16(0.f), ConstF16(1.f));
}

void FragmentModule::DefineArithmeticTypes() {
    void_id = Name(TypeVoid(), "void_id");
    bool_id = Name(TypeBool(), "bool_id");
    f32_id = Name(TypeFloat(32), "f32_id");
    i32_id = Name(TypeSInt(32), "i32_id");
    u32_id = Name(TypeUInt(32), "u32_id");

    if (use_float16) {
        f16_id = Name(TypeFloat(16), "f16_id");
    } else {
        f16_id = Name(TypeFloat(32), "f32_mediump_id");
    }

    for (u32 size = 2; size <= 4; size++) {
        const u32 i = size - 2;
        f32vec_ids.ids[i] = Name(TypeVector(f32_id, size), fmt::format("f32vec{}_id", size));
        i32vec_ids.ids[i] = Name(TypeVector(i32_id, size), fmt::format("i32vec{}_id", size));
        u32vec_ids.ids[i] = Name(TypeVector(u32_id, size), fmt::format("u32vec{}_id", size));
        bvec_ids.ids[i] = Name(TypeVector(bool_id, size), fmt::format("bvec{}_id", size));

        if (use_float16) {
            f16vec_ids.ids[i] = Name(TypeVector(f16_id, size), fmt::format("f16vec{}_id", size));
        } else {
            // Float16 not supported
            f16vec_ids.ids[i] =
                Name(TypeVector(f32_id, size), fmt::format("f32vec{}_mediump_id", size));
        }
    }
}

void FragmentModule::DefineEntryPoint() {
    AddCapability(spv::Capability::Shader);
    AddCapability(spv::Capability::SampledBuffer);
    AddCapability(spv::Capability::ImageQuery);

    if (use_float16) {
        AddCapability(spv::Capability::Float16);
    }
    if (use_fragment_shader_barycentric) {
        AddCapability(spv::Capability::FragmentBarycentricKHR);
        AddExtension("SPV_KHR_fragment_shader_barycentric");
    }
    SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);

    const Id main_type{TypeFunction(TypeVoid())};
    const Id main_func{OpFunction(TypeVoid(), spv::FunctionControlMask::MaskNone, main_type)};

    boost::container::small_vector<Id, 12> interface_ids{
        primary_color_id, texcoord_id[0], texcoord_id[1], texcoord_id[2],   texcoord0_w_id,
        normquat_id,      view_id,        color_id,       gl_frag_coord_id, gl_frag_depth_id,
    };
    if (use_fragment_shader_barycentric) {
        interface_ids.push_back(gl_bary_coord_id);
    }
    if (config.framebuffer.shadow_rendering && !use_fragment_shader_interlock) {
        interface_ids.push_back(gl_helper_invocation_id);
    }

    AddEntryPoint(spv::ExecutionModel::Fragment, main_func, "main", interface_ids);
    AddExecutionMode(main_func, spv::ExecutionMode::OriginUpperLeft);

    if (config.framebuffer.shadow_rendering) {
        // Shadow rendering doesn't write to "gl_FragDepth", so we don't need DepthReplacing.
        if (use_fragment_shader_interlock) {
            AddCapability(spv::Capability::FragmentShaderPixelInterlockEXT);
            AddExtension("SPV_EXT_fragment_shader_interlock");
            // Use PixelInterlockOrderedEXT to ensure that multiple fragment-shader invocation
            // critical-sections are processed in primitive/rasterization-order
            AddExecutionMode(main_func, spv::ExecutionMode::PixelInterlockOrderedEXT);
        }
    } else {
        // Allow writes to "gl_FragDepth"
        AddExecutionMode(main_func, spv::ExecutionMode::DepthReplacing);
    }
}

void FragmentModule::DefineUniformStructs() {
    const Id light_src_struct_id{TypeStruct( //
        f32vec_ids.Get(3),                   // specular_0
        f32vec_ids.Get(3),                   // specular_1
        f32vec_ids.Get(3),                   // diffuse
        f32vec_ids.Get(3),                   // ambient
        f32vec_ids.Get(3),                   // position
        f32vec_ids.Get(3),                   // spot_direction
        f32_id,                              // dist_atten_bias
        f32_id,                              // dist_atten_scale
        i32_id                               // spot_atten_enable
        )};

    const Id light_src_array_id{
        TypeArray(light_src_struct_id, // light_src
                  ConstU32(u32(std::tuple_size_v<decltype(FSUniformData::light_src)>)))};
    const Id lighting_lut_array_id{
        TypeArray(i32vec_ids.Get(4), // lighting_lut_offset
                  ConstU32(u32(std::tuple_size_v<decltype(FSUniformData::lighting_lut_offset)>)))};
    const Id const_color_array_id{
        TypeArray(f32vec_ids.Get(4), // const_color
                  ConstU32(u32(std::tuple_size_v<decltype(FSUniformData::const_color)>)))};
    const Id border_color_array_id{
        TypeArray(f32vec_ids.Get(4), // tex_border_color
                  ConstU32(u32(std::tuple_size_v<decltype(FSUniformData::tex_border_color)>)))};
    const Id lut_scale_array_id{
        TypeArray(f32vec_ids.Get(4), // lighting_lut_scale
                  ConstU32(u32(std::tuple_size_v<decltype(FSUniformData::lighting_lut_scale)>)))};
    const Id tev_scale_array_id{
        TypeArray(f32vec_ids.Get(4), // tev_scale
                  ConstU32(u32(std::tuple_size_v<decltype(FSUniformData::tev_scale)>)))};

    const Id shader_data_struct_id{TypeStruct( //
        i32_id,                                // framebuffer_scale
        i32_id,                                // alphatest_ref
        f32_id,                                // depth_scale
        f32_id,                                // depth_offset
        f32_id,                                // shadow_bias_constant
        f32_id,                                // shadow_bias_linear
        i32_id,                                // scissor_x1
        i32_id,                                // scissor_y1
        i32_id,                                // scissor_x2
        i32_id,                                // scissor_y2
        i32_id,                                // fog_lut_offset
        i32_id,                                // proctex_noise_lut_offset
        i32_id,                                // proctex_color_map_offset
        i32_id,                                // proctex_alpha_map_offset
        i32_id,                                // proctex_lut_offset
        i32_id,                                // proctex_diff_lut_offset
        f32_id,                                // proctex_bias
        i32_id,                                // shadow_texture_bias
        lighting_lut_array_id,                 // lighting_lut_offset
        f32vec_ids.Get(3),                     // fog_color
        f32vec_ids.Get(2),                     // proctex_noise_f
        f32vec_ids.Get(2),                     // proctex_noise_a
        f32vec_ids.Get(2),                     // proctex_noise_p
        f32vec_ids.Get(3),                     // lighting_global_ambient
        light_src_array_id,                    // light_src
        const_color_array_id,                  // const_color
        f32vec_ids.Get(4),                     // tev_combiner_buffer_color
        f32vec_ids.Get(3),                     // tex_lod_bias
        border_color_array_id,                 // tex_border_color
        f32vec_ids.Get(4),                     // blend_color
        lut_scale_array_id,                    // lighting_lut_scale
        tev_scale_array_id                     // tev_scale
        )};

    constexpr std::array<u32, 9> light_src_offsets{
        offsetof(LightSrc, specular_0),        offsetof(LightSrc, specular_1),
        offsetof(LightSrc, diffuse),           offsetof(LightSrc, ambient),
        offsetof(LightSrc, position),          offsetof(LightSrc, spot_direction),
        offsetof(LightSrc, dist_atten_bias),   offsetof(LightSrc, dist_atten_scale),
        offsetof(LightSrc, spot_atten_enable),
    };
    constexpr std::array<u32, 32> shader_data_offsets{
        offsetof(FSUniformData, framebuffer_scale),
        offsetof(FSUniformData, alphatest_ref),
        offsetof(FSUniformData, depth_scale),
        offsetof(FSUniformData, depth_offset),
        offsetof(FSUniformData, shadow_bias_constant),
        offsetof(FSUniformData, shadow_bias_linear),
        offsetof(FSUniformData, scissor_x1),
        offsetof(FSUniformData, scissor_y1),
        offsetof(FSUniformData, scissor_x2),
        offsetof(FSUniformData, scissor_y2),
        offsetof(FSUniformData, fog_lut_offset),
        offsetof(FSUniformData, proctex_noise_lut_offset),
        offsetof(FSUniformData, proctex_color_map_offset),
        offsetof(FSUniformData, proctex_alpha_map_offset),
        offsetof(FSUniformData, proctex_lut_offset),
        offsetof(FSUniformData, proctex_diff_lut_offset),
        offsetof(FSUniformData, proctex_bias),
        offsetof(FSUniformData, shadow_texture_bias),
        offsetof(FSUniformData, lighting_lut_offset),
        offsetof(FSUniformData, fog_color),
        offsetof(FSUniformData, proctex_noise_f),
        offsetof(FSUniformData, proctex_noise_a),
        offsetof(FSUniformData, proctex_noise_p),
        offsetof(FSUniformData, lighting_global_ambient),
        offsetof(FSUniformData, light_src),
        offsetof(FSUniformData, const_color),
        offsetof(FSUniformData, tev_combiner_buffer_color),
        offsetof(FSUniformData, tex_lod_bias),
        offsetof(FSUniformData, tex_border_color),
        offsetof(FSUniformData, blend_color),
        offsetof(FSUniformData, lighting_lut_scale),
        offsetof(FSUniformData, tev_scale),
    };

    Decorate(lighting_lut_array_id, spv::Decoration::ArrayStride, u32(sizeof(Common::Vec4i)));
    Decorate(light_src_array_id, spv::Decoration::ArrayStride, u32(sizeof(LightSrc)));
    Decorate(const_color_array_id, spv::Decoration::ArrayStride, u32(sizeof(Common::Vec4f)));
    Decorate(border_color_array_id, spv::Decoration::ArrayStride, u32(sizeof(Common::Vec4f)));
    Decorate(lut_scale_array_id, spv::Decoration::ArrayStride, u32(sizeof(Common::Vec4f)));
    for (u32 i = 0; i < static_cast<u32>(light_src_offsets.size()); i++) {
        MemberDecorate(light_src_struct_id, i, spv::Decoration::Offset, light_src_offsets[i]);
    }
    for (u32 i = 0; i < static_cast<u32>(shader_data_offsets.size()); i++) {
        MemberDecorate(shader_data_struct_id, i, spv::Decoration::Offset, shader_data_offsets[i]);
    }
    Decorate(shader_data_struct_id, spv::Decoration::Block);

    shader_data_id = AddGlobalVariable(
        TypePointer(spv::StorageClass::Uniform, shader_data_struct_id), spv::StorageClass::Uniform);
    Decorate(shader_data_id, spv::Decoration::DescriptorSet, 0);
    Decorate(shader_data_id, spv::Decoration::Binding, 2);
}

void FragmentModule::DefineInterface() {
    // Define interface block
    primary_color_id = DefineInput(f32vec_ids.Get(4), 1);
    texcoord_id[0] = DefineInput(f32vec_ids.Get(2), 2);
    texcoord_id[1] = DefineInput(f32vec_ids.Get(2), 3);
    texcoord_id[2] = DefineInput(f32vec_ids.Get(2), 4);
    texcoord0_w_id = DefineInput(f32_id, 5);
    if (use_fragment_shader_barycentric) {
        normquat_id = DefineInput(TypeArray(f32vec_ids.Get(4), ConstU32(3U)), 6);
        Decorate(normquat_id, spv::Decoration::PerVertexKHR);
    } else {
        normquat_id = DefineInput(f32vec_ids.Get(4), 6);
    }
    view_id = DefineInput(f32vec_ids.Get(3), 7);
    color_id = DefineOutput(f32vec_ids.Get(4), 0);

    // Define the texture unit samplers types
    image_buffer_id = TypeImage(f32_id, spv::Dim::Buffer, 0, 0, 0, 1, spv::ImageFormat::Unknown);
    image2d_id = TypeImage(f32_id, spv::Dim::Dim2D, 0, 0, 0, 1, spv::ImageFormat::Unknown);
    image_cube_id = TypeImage(f32_id, spv::Dim::Cube, 0, 0, 0, 1, spv::ImageFormat::Unknown);
    image2d_u32_id = TypeImage(u32_id, spv::Dim::Dim2D, 0, 0, 0, 1, spv::ImageFormat::Unknown);
    shadow_buffer_u32_id = TypeImage(u32_id, spv::Dim::Dim2D, 0, 0, 0, 2, spv::ImageFormat::R32ui);
    sampler_id = TypeSampler();

    // Define lighting texture buffers
    texture_buffer_lut_lf_id = DefineUniformConst(image_buffer_id, 0, 3);
    texture_buffer_lut_rg_id = DefineUniformConst(image_buffer_id, 0, 4);
    texture_buffer_lut_rgba_id = DefineUniformConst(image_buffer_id, 0, 5);

    // Define texture unit samplers
    const auto texture_type = config.texture.texture0_type.Value();
    Id tex0_type{image2d_id};
    if (texture_type == TextureType::TextureCube) {
        tex0_type = image_cube_id;
    } else if (texture_type == TextureType::Shadow2D) {
        tex0_type = image2d_u32_id;
    }
    tex0_id = DefineUniformConst(TypeSampledImage(tex0_type), 1, 0);
    tex1_id = DefineUniformConst(TypeSampledImage(image2d_id), 1, 1);
    tex2_id = DefineUniformConst(TypeSampledImage(image2d_id), 1, 2);

    // Utility textures
    if (config.framebuffer.shadow_rendering) {
        shadow_buffer = DefineUniformConst(shadow_buffer_u32_id, 2, 0);
    }

    // Define built-ins
    gl_frag_coord_id = DefineVar(f32vec_ids.Get(4), spv::StorageClass::Input);
    gl_frag_depth_id = DefineVar(f32_id, spv::StorageClass::Output);
    Decorate(gl_frag_coord_id, spv::Decoration::BuiltIn, spv::BuiltIn::FragCoord);
    Decorate(gl_frag_depth_id, spv::Decoration::BuiltIn, spv::BuiltIn::FragDepth);
    if (use_fragment_shader_barycentric) {
        gl_bary_coord_id = DefineVar(f32vec_ids.Get(3), spv::StorageClass::Input);
        Decorate(gl_bary_coord_id, spv::Decoration::BuiltIn, spv::BuiltIn::BaryCoordKHR);
    }
    if (config.framebuffer.shadow_rendering && !use_fragment_shader_interlock) {
        gl_helper_invocation_id = DefineVar(bool_id, spv::StorageClass::Input);
        Decorate(gl_helper_invocation_id, spv::Decoration::BuiltIn, spv::BuiltIn::HelperInvocation);
    }
}

std::vector<u32> GenerateFragmentShader(const FSConfig& config, const Profile& profile) {
    FragmentModule module{config, profile};
    module.Generate();
    return module.Assemble();
}

} // namespace Pica::Shader::Generator::SPIRV
