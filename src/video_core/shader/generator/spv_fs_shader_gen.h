// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <sirit/sirit.h>

#include "video_core/pica/regs_framebuffer.h"
#include "video_core/pica/regs_texturing.h"
#include "video_core/pica_types.h"

namespace Pica::Shader {
struct FSConfig;
struct Profile;
} // namespace Pica::Shader

namespace Pica::Shader::Generator::SPIRV {

using Sirit::Id;

struct VectorIds {
    /// Returns the type id of the vector with the provided size
    [[nodiscard]] constexpr Id Get(u32 size) const {
        return ids[size - 2];
    }

    std::array<Id, 3> ids;
};

class FragmentModule : public Sirit::Module {
    static constexpr u32 NUM_TEV_STAGES = 6;
    static constexpr u32 NUM_LIGHTS = 8;
    static constexpr u32 NUM_LIGHTING_SAMPLERS = 24;
    static constexpr u32 NUM_TEX_UNITS = 4;
    static constexpr u32 NUM_NON_PROC_TEX_UNITS = 3;

public:
    explicit FragmentModule(const FSConfig& config, const Profile& profile);
    ~FragmentModule();

    /// Emits SPIR-V bytecode corresponding to the provided pica fragment configuration
    void Generate();

private:
    /// Undos the host perspective transformation and applies the PICA one
    void WriteDepth();

    /// Emits code to emulate the scissor rectangle
    void WriteScissor();

    /// Writes the code to emulate fragment lighting
    void WriteLighting();

    /// Writes the code to emulate fog
    void WriteFog();

    /// Writes the code to emulate gas rendering
    void WriteGas();

    /// Writes the code to emulate shadow-map rendering
    void WriteShadow();

    /// Writes the code to emulate the specified TEV stage
    void WriteTevStage(s32 index);

    /// Defines the basic texture sampling functions for a unit
    void DefineTexSampler(u32 texture_unit);

    /// Function for sampling the procedurally generated texture unit.
    Id ProcTexSampler();

    /// Writes the if-statement condition used to evaluate alpha testing.
    void WriteAlphaTestCondition(Pica::FramebufferRegs::CompareFunc func);

    /// Samples the current fragment texel from shadow plane
    [[nodiscard]] Id SampleShadow();

    [[nodiscard]] Id AppendProcTexShiftOffset(Id v, Pica::TexturingRegs::ProcTexShift mode,
                                              Pica::TexturingRegs::ProcTexClamp clamp_mode);

    [[nodiscard]] Id AppendProcTexClamp(Id var, Pica::TexturingRegs::ProcTexClamp mode);

    [[nodiscard]] Id AppendProcTexCombineAndMap(Pica::TexturingRegs::ProcTexCombiner combiner, Id u,
                                                Id v, Id offset);

    /// Rounds the provided variable to the nearest 1/255th
    [[nodiscard]] Id Byteround(Id variable_id, u32 size = 1);

    /// Truncates the color to the bit depth of the color buffer
    [[nodiscard]] Id TruncateColor(Id color);

    /// LUT sampling uitlity
    /// For NoiseLUT/ColorMap/AlphaMap, coord=0.0 is lut[0], coord=127.0/128.0 is lut[127] and
    /// coord=1.0 is lut[127]+lut_diff[127]. For other indices, the result is interpolated using
    /// value entries and difference entries.
    [[nodiscard]] Id ProcTexLookupLUT(Id offset, Id coord);

    /// Generates random noise with proctex
    [[nodiscard]] Id ProcTexNoiseCoef(Id x);

    /// Samples a color value from the rgba texture lut
    [[nodiscard]] Id SampleProcTexColor(Id lut_coord, Id level);

    /// Lookups the lighting LUT at the provided lut_index
    [[nodiscard]] Id LookupLightingLUT(Id lut_index, Id index, Id delta);

    /// Returns the specified TEV stage source component(s)
    [[nodiscard]] Id GetSource(Pica::TexturingRegs::TevStageConfig::Source source, s32 index);

    /// Writes the color components to use for the specified TEV stage color modifier
    [[nodiscard]] Id AppendColorModifier(
        Pica::TexturingRegs::TevStageConfig::ColorModifier modifier,
        Pica::TexturingRegs::TevStageConfig::Source source, s32 tev_index);

    /// Writes the alpha component to use for the specified TEV stage alpha modifier
    [[nodiscard]] Id AppendAlphaModifier(
        Pica::TexturingRegs::TevStageConfig::AlphaModifier modifier,
        Pica::TexturingRegs::TevStageConfig::Source source, s32 index);

    /// Writes the combiner function for the color components for the specified TEV stage operation
    [[nodiscard]] Id AppendColorCombiner(Pica::TexturingRegs::TevStageConfig::Operation operation);

    /// Writes the combiner function for the alpha component for the specified TEV stage operation
    [[nodiscard]] Id AppendAlphaCombiner(Pica::TexturingRegs::TevStageConfig::Operation operation);

private:
    /// Creates a constant array of integers
    template <typename... T>
    void InitTableS32(Id table, T... elems) {
        const Id table_const{ConstS32(elems...)};
        OpStore(table, table_const);
    };

    /// Loads the member specified from the shader_data uniform struct
    template <typename... Ids>
    [[nodiscard]] Id GetShaderDataMember(Id type, Ids... ids) {
        const Id uniform_ptr{TypePointer(spv::StorageClass::Uniform, type)};
        return OpLoad(type, OpAccessChain(uniform_ptr, shader_data_id, ids...));
    }

    /// Pads the provided vector by inserting args at the end
    template <typename... Args>
    [[nodiscard]] Id PadVectorF16(Id vector, Id pad_type_id, Args&&... args) {
        return OpCompositeConstruct(pad_type_id, vector, ConstF16(args...));
    }

    /// Pads the provided vector by inserting args at the end
    template <typename... Args>
    [[nodiscard]] Id PadVectorF32(Id vector, Id pad_type_id, Args&&... args) {
        return OpCompositeConstruct(pad_type_id, vector, ConstF32(args...));
    }

    /// Defines a input variable
    [[nodiscard]] Id DefineInput(Id type, u32 location) {
        const Id input_id{DefineVar(type, spv::StorageClass::Input)};
        Decorate(input_id, spv::Decoration::Location, location);
        return input_id;
    }

    /// Defines a input variable
    [[nodiscard]] Id DefineOutput(Id type, u32 location) {
        const Id output_id{DefineVar(type, spv::StorageClass::Output)};
        Decorate(output_id, spv::Decoration::Location, location);
        return output_id;
    }

    /// Defines a uniform constant variable
    [[nodiscard]] Id DefineUniformConst(Id type, u32 set, u32 binding, bool readonly = false) {
        const Id uniform_id{DefineVar(type, spv::StorageClass::UniformConstant)};
        Decorate(uniform_id, spv::Decoration::DescriptorSet, set);
        Decorate(uniform_id, spv::Decoration::Binding, binding);
        if (readonly) {
            Decorate(uniform_id, spv::Decoration::NonWritable);
        }
        return uniform_id;
    }

    template <bool global = true>
    [[nodiscard]] Id DefineVar(Id type, spv::StorageClass storage_class) {
        const Id pointer_type_id{TypePointer(storage_class, type)};
        return global ? AddGlobalVariable(pointer_type_id, storage_class)
                      : AddLocalVariable(pointer_type_id, storage_class);
    }

    /// Returns the id of a signed integer constant of value
    [[nodiscard]] Id ConstU32(u32 value) {
        return Constant(u32_id, value);
    }

    template <typename... Args>
    [[nodiscard]] Id ConstU32(Args&&... values) {
        constexpr u32 size = static_cast<u32>(sizeof...(values));
        static_assert(size >= 2);
        const std::array constituents{Constant(u32_id, values)...};
        const Id type = size <= 4 ? u32vec_ids.Get(size) : TypeArray(u32_id, ConstU32(size));
        return ConstantComposite(type, constituents);
    }

    /// Returns the id of a signed integer constant of value
    [[nodiscard]] Id ConstS32(s32 value) {
        return Constant(i32_id, value);
    }

    template <typename... Args>
    [[nodiscard]] Id ConstS32(Args&&... values) {
        constexpr u32 size = static_cast<u32>(sizeof...(values));
        static_assert(size >= 2);
        const std::array constituents{Constant(i32_id, values)...};
        const Id type = size <= 4 ? i32vec_ids.Get(size) : TypeArray(i32_id, ConstU32(size));
        return ConstantComposite(type, constituents);
    }

    /// Returns the id of a float constant of value
    [[nodiscard]] Id ConstF32(f32 value) {
        return Constant(f32_id, value);
    }

    template <typename... Args>
    [[nodiscard]] Id ConstF32(Args... values) {
        constexpr u32 size = static_cast<u32>(sizeof...(values));
        static_assert(size >= 2);
        const std::array constituents{Constant(f32_id, values)...};
        const Id type = size <= 4 ? f32vec_ids.Get(size) : TypeArray(f32_id, ConstU32(size));
        return ConstantComposite(type, constituents);
    }

    [[nodiscard]] Id ConstF16(f32 value) {
        if (use_float16) {
            return Constant(f16_id, Pica::f16::FromFloat32(value).ToRaw());
        }
        return Constant(f16_id, value);
    }

    template <typename... Args>
    [[nodiscard]] Id ConstF16(Args... values) {
        constexpr u32 size = static_cast<u32>(sizeof...(values));
        static_assert(size >= 2);
        const std::array constituents{
            (use_float16 ? Constant(f16_id, Pica::f16::FromFloat32(values).ToRaw())
                         : Constant(f16_id, values))...};
        const Id type = size <= 4 ? f16vec_ids.Get(size) : TypeArray(f16_id, ConstU32(size));
        return ConstantComposite(type, constituents);
    }

    // Converts to 16-bit floating point representation, if supported by the platform. Otherwise,
    // preserved the 32-bit float with an optional relaxed precision decoration.
    [[nodiscard]] Id ToF16(Id var, u32 size = 1, bool relax = false) {
        if (!use_float16) [[likely]] {
            if (relax) [[unlikely]] {
                Decorate(var, spv::Decoration::RelaxedPrecision);
            }
            return var;
        }

        if (size > 1) {
            return OpFConvert(f16vec_ids.Get(size), var);
        }
        return OpFConvert(f16_id, var);
        // Note: For debugging, use OpQuantizeToF16 here simulate the behavior of OpFConvert to
        // f16 when the platform does not support float16
        // return OpQuantizeToF16(f16_id, var);
    }

    [[nodiscard]] Id ToF32(Id var, u32 size = 1) {
        if (!use_float16) [[likely]] {
            return var;
        }

        if (size > 1) {
            return OpFConvert(f32vec_ids.Get(size), var);
        }
        return OpFConvert(f32_id, var);
    }

    // Flush all NaN values of a scalar or vector to 0.0. Typically used after a normalize operation
    // due to some vendors, such as Nvidia, returning NaN when normalizing a zero vector.
    [[nodiscard]] Id SantitizeNan(Id var, u32 size = 1) {
        if (size > 1) {
            const Id is_nan{OpIsNan(bvec_ids.Get(size), var)};
            if (!use_float16) [[likely]] {
                return OpSelect(f32vec_ids.Get(size), is_nan, ConstantNull(f32vec_ids.Get(size)),
                                var);
            }
            return OpSelect(f16vec_ids.Get(size), is_nan, ConstantNull(f16vec_ids.Get(size)), var);
        }

        const Id is_nan{OpIsNan(bool_id, var)};
        if (!use_float16) [[likely]] {
            return OpSelect(f32_id, is_nan, ConstantNull(f32_id), var);
        }
        return OpSelect(f16_id, is_nan, ConstantNull(f16_id), var);
    }

    [[nodiscard]] Id F16Normalize(Id var, u32 size = 3) {
        if (!use_float16) [[likely]] {
            return OpNormalize(f32vec_ids.Get(size), var);
        }
        // Upcast to 32-bit floats to mitigate precision errors
        return ToF16(OpNormalize(f32vec_ids.Get(size), ToF32(var, size)), size);

        // TODO(wunk): Find largest component(max3), scale all components by largest component to
        // keep the intermediate dot-product below 3.0, and then do an fp16 normalize to try and
        // reclaim some precision.
    }

    // The same as F16Normalize, but flushes NaN values to 0.0 due to some vendors, such as Nvidia
    // returning NaN when normalizing a zero vector.
    [[nodiscard]] Id F16SafeNormalize(Id var, u32 size = 3) {
        return SantitizeNan(F16Normalize(var, size), size);
    }

    void DefineArithmeticTypes();
    void DefineEntryPoint();
    void DefineUniformStructs();
    void DefineInterface();
    void DefineShadowHelpers();
    Id EncodeShadow(Id pixel);
    Id DecodeShadow(Id pixel);
    Id CompareShadow(Id pixel, Id z);

private:
    FSConfig config;
    const Profile& profile;

    bool use_fragment_shader_barycentric{};
    bool use_fragment_shader_interlock{};
    bool use_float16{};

    Id void_id{};
    Id bool_id{};
    Id f32_id{};
    Id i32_id{};
    Id u32_id{};

    VectorIds bvec_ids{};
    VectorIds f32vec_ids{};
    VectorIds i32vec_ids{};
    VectorIds u32vec_ids{};

    // Depending on the platform-support, f16 might be up-casted to f32 with relaxed-precision
    // decoration
    Id f16_id{};
    VectorIds f16vec_ids{};

    Id image2d_id{};
    Id image_cube_id{};
    Id image_buffer_id{};
    Id image2d_u32_id{};
    Id shadow_buffer_u32_id{};
    Id sampler_id{};
    Id shader_data_id{};

    Id primary_color_id{};
    Id texcoord_id[NUM_NON_PROC_TEX_UNITS]{};
    Id texcoord0_w_id{};
    Id normquat_id{};
    Id view_id{};
    Id color_id{};

    Id gl_frag_coord_id{};
    Id gl_frag_depth_id{};
    Id gl_bary_coord_id{};
    Id depth{};

    Id tex0_id{};
    Id tex1_id{};
    Id tex2_id{};
    Id shadow_buffer{};
    Id texture_buffer_lut_lf_id{};
    Id texture_buffer_lut_rg_id{};
    Id texture_buffer_lut_rgba_id{};

    Id texture_buffer_lut_lf{};
    Id texture_buffer_lut_rg{};
    Id texture_buffer_lut_rgba{};

    Id rounded_primary_color{};
    Id primary_fragment_color{};
    Id secondary_fragment_color{};
    Id combiner_buffer{};
    Id next_combiner_buffer{};
    Id combiner_output{};

    Id color_results_1{};
    Id color_results_2{};
    Id color_results_3{};
    Id alpha_results_1{};
    Id alpha_results_2{};
    Id alpha_results_3{};

    Id sample_tex_unit_func[NUM_TEX_UNITS]{};
    Id write_shadow_func{};
    Id update_shadow_func{};
    Id noise1d_table{};
    Id noise2d_table{};
    Id lut_offsets{};

    void If(auto&& if_cond, auto&& if_body) {
        const Id if_header{OpLabel()};
        const Id if_body_block{OpLabel()};
        const Id merge{OpLabel()};

        // Start the if-statement
        OpBranch(if_header);

        // If header: Declares the merge block and branches to the if-body or else-body
        AddLabel(if_header);
        const Id cond{if_cond()};
        OpSelectionMerge(merge, spv::SelectionControlMask::MaskNone);
        OpBranchConditional(cond, if_body_block, merge);

        // If body: Executes when the condition is true
        AddLabel(if_body_block);
        if_body();
        OpBranch(merge);

        // Merge block: Execution resumes here after the if-statement is finished
        AddLabel(merge);
    }

    void IfElse(auto&& if_cond, auto&& if_body, auto&& else_body) {
        const Id if_header{OpLabel()};
        const Id if_body_block{OpLabel()};
        const Id else_body_block{OpLabel()};
        const Id merge{OpLabel()};

        // Start the if-statement
        OpBranch(if_header);

        // If header: Declares the merge block and branches to the if-body or else-body
        AddLabel(if_header);
        const Id cond{if_cond()};
        OpSelectionMerge(merge, spv::SelectionControlMask::MaskNone);
        OpBranchConditional(cond, if_body_block, else_body_block);

        // If body: Executes when the condition is true
        AddLabel(if_body_block);
        if_body();
        OpBranch(merge);

        // Else body: Executes when the condition is false
        AddLabel(else_body_block);
        else_body();
        OpBranch(merge);

        // Merge block: Execution resumes here after the if-statement is finished
        AddLabel(merge);
    }

    // Emits a do-while loop with the provided body and condition lambdas
    void DoWhile(auto&& while_body, auto&& while_cond) {
        const Id header{OpLabel()};
        const Id body{OpLabel()};
        const Id continue_block{OpLabel()};
        const Id merge{OpLabel()};

        // Start the loop
        OpBranch(header);

        // Loop header: Declares the merge and continue blocks, and branches to the loop body
        AddLabel(header);
        OpLoopMerge(merge, continue_block, spv::LoopControlMask::MaskNone);
        OpBranch(body);

        // Loop body: Executes at least once
        AddLabel(body);
        while_body();
        OpBranch(continue_block);

        // Continue block: Execution resumes here after the loop body is finished
        AddLabel(continue_block);
        const Id cond{while_cond()};
        OpBranchConditional(cond, header, merge);

        // Merge block: Execution resumes here after the loop is finished
        AddLabel(merge);
    };
};

/**
 * Generates the SPIR-V fragment shader program source code for the current Pica state
 * @param config ShaderCacheKey object generated for the current Pica state, used for the shader
 *               configuration (NOTE: Use state in this struct only, not the Pica registers!)
 * @param separable_shader generates shader that can be used for separate shader object
 * @returns String of the shader source code
 */
std::vector<u32> GenerateFragmentShader(const FSConfig& config, const Profile& profile);

} // namespace Pica::Shader::Generator::SPIRV
