// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include "common/vector_math.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/shader/generator/pica_fs_config.h"
#include "video_core/shader/generator/shader_uniforms.h"

namespace Memory {
class MemorySystem;
}

namespace Pica {
class PicaCore;
}

namespace VideoCore {

class RasterizerAccelerated : public RasterizerInterface {
public:
    explicit RasterizerAccelerated(Memory::MemorySystem& memory, Pica::PicaCore& pica);
    virtual ~RasterizerAccelerated() = default;

    void AddTriangle(const Pica::OutputVertex& v0, const Pica::OutputVertex& v1,
                     const Pica::OutputVertex& v2) override;

#ifdef ENABLE_FREECAM
    void SetFreeCam(const std::array<f32, 16>& matrix, bool skip_2d) override;
#endif

    bool UpdateGasAccMax() override;
    void SyncGasFeedback() override;

protected:
    /// Sync vertex and framgent uniforms from PICA registers
    void SyncDrawUniforms();

    /// Restarts the gas density max or loads it into the host GPU before an accumulation draw
    void PrepareGasAccumulation();

    /// Writes the gas density max that the next accumulation starts from
    virtual void WriteGasFeedback(u16 value) = 0;

    /// Copies the gas density max to the copy that the shading pass reads
    virtual void CopyGasFeedback() = 0;

    /// Reads the gas density max and its copy from the host GPU
    virtual std::array<u16, 2> ReadGasFeedback() = 0;

protected:
    /// Structure that the hardware rendered vertices are composed of
    struct HardwareVertex {
        HardwareVertex() = default;
        HardwareVertex(const Pica::OutputVertex& v, bool flip_quaternion);

        Common::Vec4f position;
        Common::Vec4f color;
        Common::Vec2f tex_coord0;
        Common::Vec2f tex_coord1;
        Common::Vec2f tex_coord2;
        float tex_coord0_w;
        Common::Vec4f normquat;
        Common::Vec3f view;
    };

    struct VertexArrayInfo {
        u32 vs_input_index_min;
        u32 vs_input_index_max;
        u32 vs_input_size;

        bool Invalid() const {
            return vs_input_index_min == 0 && vs_input_index_max == 0 && vs_input_size == 0;
        }
    };

    /// Retrieve the range and the size of the input vertex
    VertexArrayInfo AnalyzeVertexArray(bool is_indexed, u32 stride_alignment = 1);

protected:
    Memory::MemorySystem& memory;
    Pica::PicaCore& pica;
    Pica::RegsInternal& regs;
    std::vector<HardwareVertex> vertex_batch;
    Pica::Shader::UserConfig user_config{};
    Pica::Shader::Generator::VSUniformData vs_data{};
    Pica::Shader::Generator::FSUniformData fs_data{};
    bool vs_data_dirty = true;
    bool fs_data_dirty = true;

    /// The host GPU holds a newer gas density max than GPUREG_GAS_ACCMAX_FEEDBACK
    bool gas_feedback_on_gpu = false;
    /// GPUREG_GAS_ACCMAX is the reciprocal of the copy of the gas density max on the host GPU
    bool gas_acc_max_on_gpu = false;
};

} // namespace VideoCore
