// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <bitset>
#include <span>

#include "video_core/shader/generator/pica_fs_config.h"

namespace Pica::Shader {

FramebufferConfig::FramebufferConfig(const Pica::RegsInternal& regs, bool store_color_format) {
    const auto& output_merger = regs.framebuffer.output_merger;
    scissor_test_mode.Assign(regs.rasterizer.scissor_test.mode);
    depthmap_enable.Assign(regs.rasterizer.depthmap_enable);
    shadow_rendering.Assign(regs.framebuffer.IsShadowRendering());
    gas_accumulation.Assign(regs.framebuffer.IsGasAccumulation());
    alpha_test_func.Assign(output_merger.alpha_test.enable
                               ? output_merger.alpha_test.func.Value()
                               : Pica::FramebufferRegs::CompareFunc::Always);

    alphablend_enable.Assign(output_merger.alphablend_enable);
    requested_logic_op = output_merger.logic_op;

    color_format.Assign(store_color_format ? regs.framebuffer.framebuffer.color_format.Value()
                                           : NoColorFormat);

    logic_op.Assign(Pica::FramebufferRegs::LogicOp::Copy);

    if (alphablend_enable) {
        requested_rgb_blend.eq = output_merger.alpha_blending.blend_equation_rgb.Value();
        requested_rgb_blend.src_factor = output_merger.alpha_blending.factor_source_rgb;
        requested_rgb_blend.dst_factor = output_merger.alpha_blending.factor_dest_rgb;

        requested_alpha_blend.eq = output_merger.alpha_blending.blend_equation_a.Value();
        requested_alpha_blend.src_factor = output_merger.alpha_blending.factor_source_a;
        requested_alpha_blend.dst_factor = output_merger.alpha_blending.factor_dest_a;
    }
}

void FramebufferConfig::Normalize() {
    // Gas accumulation skips the whole output merger
    if (gas_accumulation) {
        alpha_test_func.Assign(Pica::FramebufferRegs::CompareFunc::Always);
        alphablend_enable.Assign(0);
        color_format.Assign(NoColorFormat);
        requested_rgb_blend = {};
        requested_alpha_blend = {};
        requested_logic_op = Pica::FramebufferRegs::LogicOp::Copy;
        return;
    }

    // The shaders only read the blending to emulate min/max
    if (!requested_rgb_blend.RequiresMinMaxEmulation()) {
        requested_rgb_blend = {};
    }
    if (!requested_alpha_blend.RequiresMinMaxEmulation()) {
        requested_alpha_blend = {};
    }
}

void FramebufferConfig::ApplyProfile(const Profile& profile) {
    using ColorFormat = Pica::FramebufferRegs::ColorFormat;
    if (color_format == ColorFormat::RGB565 || color_format == ColorFormat::RGB5A1 ||
        color_format == ColorFormat::RGBA4) {
        const auto& traits = profile.vk_format_traits[static_cast<u32>(color_format.Value())];
        truncate_color.Assign(!profile.is_vulkan || !traits.needs_conversion);
    }

    // Emulate logic op in the shader if needed and not supported.
    if (!profile.has_logic_op && !alphablend_enable) {
        logic_op.Assign(requested_logic_op);
    }

    if (!alphablend_enable) {
        return;
    }

    // Check if we don't need blend min/max emulation.
    if (profile.has_blend_minmax_factor) {
        requested_rgb_blend.SetMinMaxEmulationDisabled();
        requested_alpha_blend.SetMinMaxEmulationDisabled();
    } else if (profile.is_vulkan) {
        // VK_BLEND_OP_MIN/MAX ignore the blend factors, unlike the PICA hardware.
        if (requested_rgb_blend.UsesNoOpFactors()) {
            requested_rgb_blend.SetMinMaxEmulationDisabled();
        }
        if (requested_alpha_blend.UsesNoOpFactors()) {
            requested_alpha_blend.SetMinMaxEmulationDisabled();
        }
    }
}

namespace {

using TevStageConfig = Pica::TexturingRegs::TevStageConfig;
using TevSource = TevStageConfig::Source;
using TevOperation = TevStageConfig::Operation;

// Components of a combiner value, as bit masks
constexpr u32 TevRed = 1 << 0;
constexpr u32 TevGreen = 1 << 1;
constexpr u32 TevBlue = 1 << 2;
constexpr u32 TevAlpha = 1 << 3;
constexpr u32 TevRgb = TevRed | TevGreen | TevBlue;
constexpr u32 TevRgba = TevRgb | TevAlpha;

/// The color or the alpha part of a texture combiner stage
struct TevPart {
    std::array<TevSource, 3> sources;
    std::array<u32, 3> modifiers;
    TevOperation op;
    u32 scale;
    bool is_alpha;
};

TevPart GetTevPart(const TevStageConfig& stage, bool is_alpha) {
    if (is_alpha) {
        return {{stage.alpha_source1, stage.alpha_source2, stage.alpha_source3},
                {static_cast<u32>(stage.alpha_modifier1.Value()),
                 static_cast<u32>(stage.alpha_modifier2.Value()),
                 static_cast<u32>(stage.alpha_modifier3.Value())},
                stage.alpha_op,
                stage.alpha_scale,
                true};
    }
    return {{stage.color_source1, stage.color_source2, stage.color_source3},
            {static_cast<u32>(stage.color_modifier1.Value()),
             static_cast<u32>(stage.color_modifier2.Value()),
             static_cast<u32>(stage.color_modifier3.Value())},
            stage.color_op,
            stage.color_scale,
            false};
}

TevStageConfig MakeTevStage(const TevPart& color, const TevPart& alpha) {
    using ColorModifier = TevStageConfig::ColorModifier;
    using AlphaModifier = TevStageConfig::AlphaModifier;
    TevStageConfig stage{};
    stage.color_source1.Assign(color.sources[0]);
    stage.color_source2.Assign(color.sources[1]);
    stage.color_source3.Assign(color.sources[2]);
    stage.alpha_source1.Assign(alpha.sources[0]);
    stage.alpha_source2.Assign(alpha.sources[1]);
    stage.alpha_source3.Assign(alpha.sources[2]);
    stage.color_modifier1.Assign(static_cast<ColorModifier>(color.modifiers[0]));
    stage.color_modifier2.Assign(static_cast<ColorModifier>(color.modifiers[1]));
    stage.color_modifier3.Assign(static_cast<ColorModifier>(color.modifiers[2]));
    stage.alpha_modifier1.Assign(static_cast<AlphaModifier>(alpha.modifiers[0]));
    stage.alpha_modifier2.Assign(static_cast<AlphaModifier>(alpha.modifiers[1]));
    stage.alpha_modifier3.Assign(static_cast<AlphaModifier>(alpha.modifiers[2]));
    stage.color_op.Assign(color.op);
    stage.alpha_op.Assign(alpha.op);
    stage.color_scale.Assign(color.scale);
    stage.alpha_scale.Assign(alpha.scale);
    return stage;
}

/// Number of operands that a combiner operation reads
u32 TevOperandCount(TevOperation op, bool is_alpha) {
    switch (op) {
    case TevOperation::Replace:
        return 1;
    case TevOperation::Modulate:
    case TevOperation::Add:
    case TevOperation::AddSigned:
    case TevOperation::Subtract:
        return 2;
    case TevOperation::Dot3_RGB:
    case TevOperation::Dot3_RGBA:
        // The alpha combiner has no dot product
        return is_alpha ? 3 : 2;
    default:
        return 3;
    }
}

/// Components of the source read by the component modifier
u32 TevModifierReads(u32 modifier, bool is_alpha) {
    if (is_alpha) {
        using AlphaModifier = TevStageConfig::AlphaModifier;
        switch (static_cast<AlphaModifier>(modifier)) {
        case AlphaModifier::SourceRed:
        case AlphaModifier::OneMinusSourceRed:
            return TevRed;
        case AlphaModifier::SourceGreen:
        case AlphaModifier::OneMinusSourceGreen:
            return TevGreen;
        case AlphaModifier::SourceBlue:
        case AlphaModifier::OneMinusSourceBlue:
            return TevBlue;
        default:
            return TevAlpha;
        }
    }
    using ColorModifier = TevStageConfig::ColorModifier;
    switch (static_cast<ColorModifier>(modifier)) {
    case ColorModifier::SourceColor:
    case ColorModifier::OneMinusSourceColor:
        return TevRgb;
    case ColorModifier::SourceAlpha:
    case ColorModifier::OneMinusSourceAlpha:
        return TevAlpha;
    case ColorModifier::SourceRed:
    case ColorModifier::OneMinusSourceRed:
        return TevRed;
    case ColorModifier::SourceGreen:
    case ColorModifier::OneMinusSourceGreen:
        return TevGreen;
    case ColorModifier::SourceBlue:
    case ColorModifier::OneMinusSourceBlue:
        return TevBlue;
    default:
        return TevRgba;
    }
}

/// A stage that replaces with the previous output, which is skipped when its multipliers are 1
bool IsPassThroughTevStage(const TevStageConfig& stage, bool consider_multipliers) {
    bool is_passthrough =
        stage.color_op == TevOperation::Replace && stage.alpha_op == TevOperation::Replace &&
        stage.color_source1 == TevSource::Previous && stage.alpha_source1 == TevSource::Previous &&
        stage.color_modifier1 == TevStageConfig::ColorModifier::SourceColor &&
        stage.alpha_modifier1 == TevStageConfig::AlphaModifier::SourceAlpha;

    if (consider_multipliers) {
        is_passthrough =
            is_passthrough && stage.GetColorMultiplier() == 1 && stage.GetAlphaMultiplier() == 1;
    }
    return is_passthrough;
}

/// Resets the operands that the combiner does not read.
/// Stage 0 reads source3 in place of Previous.
void NormalizeTevOperands(TevPart& part, u32 stage_index) {
    const u32 count = TevOperandCount(part.op, part.is_alpha);
    const auto read_sources = std::span{part.sources}.first(count);
    bool keep_source3 = false;
    if (stage_index == 0) {
        std::ranges::replace(read_sources, TevSource::Previous, part.sources[2]);
        keep_source3 = std::ranges::find(read_sources, TevSource::Previous) != read_sources.end();
    }
    for (u32 i = count; i < 3; i++) {
        if (i != 2 || !keep_source3) {
            part.sources[i] = TevSource::PrimaryColor;
        }
        part.modifiers[i] = 0;
    }
}

/// Normalize the stage so that parts that are unread become a replace of the previous output,
/// and stages that output the previous value unchanged become the pass-through stage.
TevStageConfig NormalizeTevStage(const TevStageConfig& stage, u32 stage_index, bool color_read,
                                 bool alpha_read) {
    constexpr TevStageConfig pass_through{.sources_raw = 0xF000F};
    if (IsPassThroughTevStage(stage, true)) {
        return pass_through;
    }

    TevPart color = GetTevPart(stage, false);
    TevPart alpha = GetTevPart(stage, true);
    const auto normalize = [stage_index](TevPart& part, bool read) {
        if (read) {
            NormalizeTevOperands(part, stage_index);
            return;
        }
        part.sources = {TevSource::Previous, TevSource::PrimaryColor, TevSource::PrimaryColor};
        part.modifiers = {};
        part.op = TevOperation::Replace;
        part.scale = 0;
    };
    if (color.op == TevOperation::Dot3_RGBA && (color_read || alpha_read)) {
        // The color result is also the alpha output, so the alpha fields are not read
        normalize(color, true);
        alpha.sources = {};
        alpha.modifiers = {};
        alpha.op = TevOperation::Replace;
        alpha.scale = 0;
    } else {
        normalize(color, color_read);
        normalize(alpha, alpha_read);
    }

    // The multipliers are uniforms. The config only keeps them where they decide whether the
    // stage passes the previous output through unchanged.
    TevStageConfig result = MakeTevStage(color, alpha);
    if (!IsPassThroughTevStage(result, false)) {
        result.scales_raw = 0;
        return result;
    }
    if (IsPassThroughTevStage(result, true)) {
        return pass_through;
    }
    if (result.GetColorMultiplier() == 1) {
        result.color_scale.Assign(0);
    }
    if (result.GetAlphaMultiplier() == 1) {
        result.alpha_scale.Assign(0);
    }
    return result;
}

struct TevStageReads {
    u32 previous{};
    u32 buffer{};
};

/// The gas unit reads one of the sources and operands for the color and one for the alpha, without
/// the one-minus bit. Move them to slot 3 so that the stage keeps only what the unit reads.
TevStageConfig NormalizeGasTevStage(const TevStageConfig& stage) {
    const auto normalize = [](TevPart part) {
        const u32 slot = GasWordSlot(part.sources[0], part.sources[1]);
        const bool reads_zero = part.sources[slot] == TevSource::Previous ||
                                part.sources[slot] == TevSource::PreviousBuffer;
        part.sources = {TevSource::Previous, TevSource::Previous,
                        reads_zero ? TevSource::Previous : part.sources[slot]};
        part.modifiers = {0, 0, reads_zero ? 0u : part.modifiers[slot] & ~1u};
        part.op = TevOperation::Replace;
        part.scale = 0;
        return part;
    };
    return MakeTevStage(normalize(GetTevPart(stage, false)), normalize(GetTevPart(stage, true)));
}

/// The gas unit reads only the red channel of the previous stage, the combiner buffer reads as zero
TevStageReads GetGasTevStageReads() {
    return {.previous = TevRed};
}

TevStageReads GetTevStageReads(const TevStageConfig& stage, u32 output_read) {
    if (IsPassThroughTevStage(stage, true)) {
        return {.previous = output_read};
    }
    TevStageReads reads{};
    const auto add_reads = [&reads](const TevPart& part) {
        const u32 count = TevOperandCount(part.op, part.is_alpha);
        for (u32 i = 0; i < count; i++) {
            const u32 components = TevModifierReads(part.modifiers[i], part.is_alpha);
            if (part.sources[i] == TevSource::Previous) {
                reads.previous |= components;
            } else if (part.sources[i] == TevSource::PreviousBuffer) {
                reads.buffer |= components;
            }
        }
    };
    const TevPart color = GetTevPart(stage, false);
    const bool is_dot3_rgba = color.op == TevOperation::Dot3_RGBA;
    if (is_dot3_rgba || (output_read & TevRgb) != 0) {
        add_reads(color);
    }
    if (!is_dot3_rgba && (output_read & TevAlpha) != 0) {
        add_reads(GetTevPart(stage, true));
    }
    return reads;
}

} // Anonymous namespace

TextureConfig::TextureConfig(const Pica::RegsInternal& regs) {
    texture0_type.Assign(regs.texturing.texture0.type);
    texture2_use_coord1.Assign(regs.texturing.main_config.texture2_use_coord1 != 0);
    combiner_buffer_input.Assign(regs.texturing.tev_combiner_buffer_input.update_mask_rgb.Value() |
                                 regs.texturing.tev_combiner_buffer_input.update_mask_a.Value()
                                     << 4);
    fog_mode.Assign(regs.texturing.fog_mode);
    fog_flip.Assign(regs.texturing.fog_flip != 0);
    shadow_texture_orthographic.Assign(regs.texturing.shadow.orthographic != 0);
    gas_accumulation.Assign(regs.framebuffer.IsGasAccumulation());

    const auto pica_textures = regs.texturing.GetTextures();
    for (u32 tex_index = 0; tex_index < 3; tex_index++) {
        requested_wrap[tex_index].s = pica_textures[tex_index].config.wrap_s;
        requested_wrap[tex_index].t = pica_textures[tex_index].config.wrap_t;

        texture_border_color[tex_index].enable_s.Assign(false);
        texture_border_color[tex_index].enable_t.Assign(false);
    }

    const auto& stages = regs.texturing.GetTevStages();
    for (std::size_t i = 0; i < tev_stages.size(); i++) {
        tev_stages[i] = {stages[i].sources_raw, stages[i].modifiers_raw, stages[i].ops_raw,
                         stages[i].scales_raw};
    }
}

void TextureConfig::Normalize() {
    // Gas accumulation only reads the red channel of the last stage, and no fog applies
    if (gas_accumulation) {
        fog_mode.Assign(Pica::TexturingRegs::FogMode::None);
    }
    const bool gas_shading = fog_mode == Pica::TexturingRegs::FogMode::Gas;
    fog_flip.Assign(fog_mode == Pica::TexturingRegs::FogMode::Fog && fog_flip != 0);
    const bool is_shadow_texture = texture0_type == Pica::TexturingRegs::TextureConfig::Shadow2D ||
                                   texture0_type == Pica::TexturingRegs::TextureConfig::ShadowCube;
    shadow_texture_orthographic.Assign(is_shadow_texture && shadow_texture_orthographic != 0);

    // Only clamp to border is read by the shader generators
    using WrapMode = Pica::TexturingRegs::TextureConfig::WrapMode;
    for (TextureWrap& wrap : requested_wrap) {
        if (wrap.s != WrapMode::ClampToBorder) {
            wrap.s = WrapMode::ClampToEdge;
        }
        if (wrap.t != WrapMode::ClampToBorder) {
            wrap.t = WrapMode::ClampToEdge;
        }
    }

    // Normalize the combiner stages from the last one back to the first, keeping only the parts of
    // each stage's output (color, alpha) that are read. A part is read by the final output (stage
    // 5), by the next stage through Previous, or by a later stage through the combiner buffer when
    // current stage updates it. Stage i reads the buffer as stages 0 to i - 2 left it. Buffer
    // updates that no later stage reads are dropped.
    const u32 buffer_input = combiner_buffer_input;
    std::array<u32, 6> output_read{};
    std::array<u32, 6> buffer_read{};
    output_read[5] = gas_accumulation ? TevRed : TevRgba;
    u32 buffer_update_mask = 0;
    for (s32 i = 5; i >= 0; i--) {
        const u32 updated = (i < 4 && ((buffer_input >> i) & 1) != 0 ? TevRgb : 0) |
                            (i < 4 && ((buffer_input >> (i + 4)) & 1) != 0 ? TevAlpha : 0);
        const u32 update_read = buffer_read[i] & updated;
        if ((update_read & TevRgb) != 0) {
            buffer_update_mask |= 1u << i;
        }
        if ((update_read & TevAlpha) != 0) {
            buffer_update_mask |= 1u << (i + 4);
        }
        if (i > 0) {
            buffer_read[i - 1] |= buffer_read[i] & ~updated;
        }

        const u32 read = output_read[i] | update_read;
        const bool is_gas_stage = i == 5 && gas_shading;
        const TevStageConfig stage =
            is_gas_stage
                ? NormalizeGasTevStage(tev_stages[i])
                : NormalizeTevStage(tev_stages[i], i, (read & TevRgb) != 0, (read & TevAlpha) != 0);
        tev_stages[i] = {stage.sources_raw, stage.modifiers_raw, stage.ops_raw, stage.scales_raw};

        const TevStageReads reads =
            is_gas_stage ? GetGasTevStageReads() : GetTevStageReads(stage, read);
        if (i > 0) {
            output_read[i - 1] |= reads.previous;
        }
        if (i > 1) {
            buffer_read[i - 2] |= reads.buffer;
        }
    }
    combiner_buffer_input.Assign(buffer_update_mask);
}

void TextureConfig::ApplyProfile(const Profile& profile) {
    // Emulate custom border color if needed and not supported.
    if (profile.has_custom_border_color) {
        return;
    }

    for (u32 i = 0; i < 3; i++) {
        texture_border_color[i].enable_s.Assign(
            requested_wrap[i].s == Pica::TexturingRegs::TextureConfig::WrapMode::ClampToBorder);

        texture_border_color[i].enable_t.Assign(
            requested_wrap[i].t == Pica::TexturingRegs::TextureConfig::WrapMode::ClampToBorder);
    }
}

LightConfig::LightConfig(const Pica::LightingRegs& regs) {
    if (regs.disable) {
        return;
    }

    enable.Assign(1);
    src_num.Assign(regs.max_light_index + 1);
    config.Assign(regs.config0.config);
    enable_primary_alpha.Assign(regs.config0.enable_primary_alpha);
    enable_secondary_alpha.Assign(regs.config0.enable_secondary_alpha);
    bump_mode.Assign(regs.config0.bump_mode);
    bump_selector.Assign(regs.config0.bump_selector);
    bump_renorm.Assign(regs.config0.disable_bump_renorm == 0);
    clamp_highlights.Assign(regs.config0.clamp_highlights != 0);

    enable_shadow.Assign(regs.config0.enable_shadow != 0);
    if (enable_shadow) {
        shadow_primary.Assign(regs.config0.shadow_primary != 0);
        shadow_secondary.Assign(regs.config0.shadow_secondary != 0);
        shadow_invert.Assign(regs.config0.shadow_invert != 0);
        shadow_alpha.Assign(regs.config0.shadow_alpha != 0);
        shadow_selector.Assign(regs.config0.shadow_selector);
    }

    for (u32 light_index = 0; light_index <= regs.max_light_index; ++light_index) {
        const u32 num = regs.light_enable.GetNum(light_index);
        const auto& light = regs.light[num];
        lights[light_index].num.Assign(num);
        lights[light_index].directional.Assign(light.config.directional != 0);
        lights[light_index].two_sided_diffuse.Assign(light.config.two_sided_diffuse != 0);
        lights[light_index].dist_atten_enable.Assign(!regs.IsDistAttenDisabled(num));
        if (!regs.IsSpotAttenDisabled(num)) {
            spot_atten.Assign(1);
        }
        lights[light_index].geometric_factor_0.Assign(light.config.geometric_factor_0 != 0);
        lights[light_index].geometric_factor_1.Assign(light.config.geometric_factor_1 != 0);
        lights[light_index].shadow_enable.Assign(!regs.IsShadowDisabled(num));
    }

    lut_d0.enable.Assign(regs.config1.disable_lut_d0 == 0);
    if (lut_d0.enable) {
        lut_d0.abs_input.Assign(regs.abs_lut_input.disable_d0 == 0);
        lut_d0.type.Assign(regs.lut_input.d0.Value());
    }

    lut_d1.enable.Assign(regs.config1.disable_lut_d1 == 0);
    if (lut_d1.enable) {
        lut_d1.abs_input.Assign(regs.abs_lut_input.disable_d1 == 0);
        lut_d1.type.Assign(regs.lut_input.d1.Value());
    }

    // This is a dummy field due to lack of the corresponding register
    lut_sp.enable.Assign(1);
    lut_sp.abs_input.Assign(regs.abs_lut_input.disable_sp == 0);
    lut_sp.type.Assign(regs.lut_input.sp.Value());

    lut_fr.enable.Assign(regs.config1.disable_lut_fr == 0);
    if (lut_fr.enable) {
        lut_fr.abs_input.Assign(regs.abs_lut_input.disable_fr == 0);
        lut_fr.type.Assign(regs.lut_input.fr.Value());
    }

    lut_rr.enable.Assign(regs.config1.disable_lut_rr == 0);
    if (lut_rr.enable) {
        lut_rr.abs_input.Assign(regs.abs_lut_input.disable_rr == 0);
        lut_rr.type.Assign(regs.lut_input.rr.Value());
    }

    lut_rg.enable.Assign(regs.config1.disable_lut_rg == 0);
    if (lut_rg.enable) {
        lut_rg.abs_input.Assign(regs.abs_lut_input.disable_rg == 0);
        lut_rg.type.Assign(regs.lut_input.rg.Value());
    }

    lut_rb.enable.Assign(regs.config1.disable_lut_rb == 0);
    if (lut_rb.enable) {
        lut_rb.abs_input.Assign(regs.abs_lut_input.disable_rb == 0);
        lut_rb.type.Assign(regs.lut_input.rb.Value());
    }
}

void LightConfig::Normalize() {
    // The spot attenuation LUT is only read when a light enables spot attenuation
    if (!LightingRegs::IsLightingSamplerSupported(
            config, LightingRegs::LightingSampler::SpotlightAttenuation)) {
        spot_atten.Assign(0);
    }
    if (!spot_atten) {
        lut_sp = {};
        lut_sp.enable.Assign(1);
    }

    // If all lights have shadowing disabled, then this should be considered as shadowing disabled
    // globally
    const auto is_any_light_shadowing = [this]() -> bool {
        for (u32 light_index = 0; light_index < src_num; ++light_index) {
            const Light& light = lights[light_index];
            if (light.shadow_enable) {
                return true;
            }
        }
        return false;
    };

    // Shadow alpha-compositing is applied regardless of the number of shadow-enabled lights and
    // only actually does something if the primary/secondary alpha-components are enabled
    const bool is_shadowing_alpha_composited =
        shadow_alpha && (enable_primary_alpha || enable_secondary_alpha);
    // Lights only use the shadow-sample if shadow-primary/secondary is enabled
    const bool is_shadowing_color_composited = shadow_primary || shadow_secondary;

    const bool is_global_shadowing = is_shadowing_alpha_composited;
    const bool is_light_shadowing = is_shadowing_color_composited && is_any_light_shadowing();

    // If shadows don't actually have any effect, then fully disable shadows
    if (!(enable_shadow && (is_global_shadowing || is_light_shadowing))) {
        // Disable shadow sampling globally
        enable_shadow.Assign(0);
        // Disable shadow sampling for each light
        for (Light& light : lights) {
            light.shadow_enable.Assign(0);
        }
        // Disable all shadow compositing/selection configurations
        shadow_primary.Assign(0);
        shadow_secondary.Assign(0);
        shadow_invert.Assign(0);
        shadow_alpha.Assign(0);
        shadow_selector.Assign(0);
    }

    // The fresnel LUT only feeds the alpha outputs
    if (!enable_primary_alpha && !enable_secondary_alpha) {
        lut_fr = {};
    }

    // The alpha outputs are only written from the fresnel LUT or the shadow
    if (!lut_fr.enable && !shadow_alpha) {
        enable_primary_alpha.Assign(0);
        enable_secondary_alpha.Assign(0);
    }
}

ProcTexConfig::ProcTexConfig(const Pica::TexturingRegs& regs) {
    if (!regs.main_config.texture3_enable) {
        return;
    }

    enable.Assign(1);
    coord.Assign(regs.main_config.texture3_coordinates);
    u_clamp.Assign(regs.proctex.u_clamp);
    v_clamp.Assign(regs.proctex.v_clamp);
    color_combiner.Assign(regs.proctex.color_combiner);
    alpha_combiner.Assign(regs.proctex.alpha_combiner);
    separate_alpha.Assign(regs.proctex.separate_alpha);
    noise_enable.Assign(regs.proctex.noise_enable);
    u_shift.Assign(regs.proctex.u_shift);
    v_shift.Assign(regs.proctex.v_shift);
    lut_width = regs.proctex_lut.width;
    lut_offset0 = regs.proctex_lut_offset.level0;
    lut_offset1 = regs.proctex_lut_offset.level1;
    lut_offset2 = regs.proctex_lut_offset.level2;
    lut_offset3 = regs.proctex_lut_offset.level3;
    lod_min = regs.proctex_lut.lod_min;
    lod_max = regs.proctex_lut.lod_max;
    lut_filter.Assign(regs.proctex_lut.filter);
}

FramebufferConfig::ColorTruncation FramebufferConfig::GetColorTruncation() const {
    using ColorFormat = Pica::FramebufferRegs::ColorFormat;
    // Blend factors read the source alpha with its full precision
    const bool blend = alphablend_enable != 0;
    std::array<u32, 4> bits{8, 8, 8, 8};
    switch (color_format) {
    case ColorFormat::RGB565:
        bits = {5, 6, 5, 8};
        break;
    case ColorFormat::RGB5A1:
        bits = {5, 5, 5, blend ? 8u : 1u};
        break;
    case ColorFormat::RGBA4:
        bits = {4, 4, 4, blend ? 8u : 4u};
        break;
    default:
        break;
    }

    ColorTruncation result{};
    for (std::size_t i = 0; i < bits.size(); i++) {
        const u32 n = bits[i];
        result.divisor[i] = 1u << (8 - n);
        result.multiplier[i] = n == 1 ? 255 : 1u << (8 - n);
        result.low_divisor[i] = n == 1 ? 256 : 1u << (2 * n - 8);
    }
    return result;
}

FSConfig::FSConfig(const Pica::RegsInternal& regs, bool normalize, bool store_color_format)
    : framebuffer{regs, store_color_format}, texture{regs}, lighting{regs.lighting},
      proctex{regs.texturing} {
    if (normalize) {
        Normalize();
    }
}

void FSConfig::Normalize() {
    framebuffer.Normalize();
    texture.Normalize();
    lighting.Normalize();

    // Inputs that no combiner stage reads get the values of a disabled unit. The normalized
    // stages only have the sources that the shaders read.
    std::bitset<16> sources_read;
    for (const TevStageConfig stage : texture.tev_stages) {
        for (const TevSource source : {stage.color_source1.Value(), stage.color_source2.Value(),
                                       stage.color_source3.Value(), stage.alpha_source1.Value(),
                                       stage.alpha_source2.Value(), stage.alpha_source3.Value()}) {
            sources_read.set(static_cast<u32>(source));
        }
    }
    if (!sources_read[static_cast<u32>(TevSource::PrimaryFragmentColor)] &&
        !sources_read[static_cast<u32>(TevSource::SecondaryFragmentColor)]) {
        lighting = {};
    }

    std::bitset<4> units_read;
    for (u32 unit = 0; unit < 4; unit++) {
        units_read[unit] = sources_read[static_cast<u32>(TevSource::Texture0) + unit];
    }
    if (lighting.enable) {
        using BumpMode = Pica::LightingRegs::LightingBumpMode;
        if (lighting.bump_mode == BumpMode::NormalMap ||
            lighting.bump_mode == BumpMode::TangentMap) {
            units_read.set(lighting.bump_selector);
        }
        if (lighting.enable_shadow) {
            units_read.set(lighting.shadow_selector);
        }
    }

    if (!units_read[3]) {
        proctex = {};
    }
    using WrapMode = Pica::TexturingRegs::TextureConfig::WrapMode;
    for (u32 unit = 0; unit < 3; unit++) {
        if (!units_read[unit]) {
            texture.texture_border_color[unit] = {};
            texture.requested_wrap[unit] = {WrapMode::ClampToEdge, WrapMode::ClampToEdge};
        }
    }
    if (!units_read[0]) {
        texture.texture0_type.Assign(Pica::TexturingRegs::TextureConfig::Disabled);
        texture.shadow_texture_orthographic.Assign(0);
    }
    if (!units_read[2]) {
        texture.texture2_use_coord1.Assign(0);
    }
}

} // namespace Pica::Shader
