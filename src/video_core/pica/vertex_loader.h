// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include "core/memory.h"
#include "video_core/pica/output_vertex.h"
#include "video_core/pica/regs_pipeline.h"
#include "video_core/pica/regs_shader.h"

namespace Memory {
class MemorySystem;
}

namespace Pica {

class VertexLoader {
public:
    explicit VertexLoader(Memory::MemorySystem& memory_, const PipelineRegs& regs);
    ~VertexLoader();

    void LoadVertex(PAddr base_address, u32 index, u32 vertex, AttributeBuffer& input,
                    AttributeBuffer& input_default_attributes) const;

    template <typename T>
    void LoadAttribute(PAddr source_addr, u32 attrib, AttributeBuffer& out) const {
        const T* data = reinterpret_cast<const T*>(memory.GetPhysicalPointer(source_addr));
        for (u32 comp = 0; comp < vertex_attribute_elements[attrib]; ++comp) {
            out[attrib][comp] = f24::FromFloat32(data[comp]);
        }
    }

    int GetNumTotalAttributes() const {
        return num_total_attributes;
    }

    /**
     * Prepares LoadVertexToRegisters for the vertices from vertex_min to vertex_max.
     */
    bool PrepareLoadToRegisters(PAddr base_address, u32 vertex_min, u32 vertex_max,
                                const ShaderRegs& vs, const AttributeBuffer& default_attributes);

    /**
     * Loads the attributes of the draw that are constant for every vertex into count input
     * buffers. Needed once per input buffer and draw.
     */
    void LoadConstantsToRegisters(AttributeBuffer* inputs, u32 count) const {
        for (u32 i = 0; i < num_constant_loads; ++i) {
            const ConstantLoad& load = constant_loads[i];
            for (u32 j = 0; j < count; ++j) {
                inputs[j][load.input_register] = *load.value;
            }
        }
    }

    /// Loads a vertex into the vertex shader input registers.
    void LoadVertexToRegisters(u32 vertex, AttributeBuffer& input_registers) const {
        const std::size_t offset = vertex - first_vertex;
        for (u32 i = 0; i < num_register_loads; ++i) {
            const RegisterLoad& load = register_loads[i];
            load.function(load.data + load.stride * offset, input_registers[load.input_register]);
        }
    }

private:
    using LoadFunction = void (*)(const u8* source, Common::Vec4<f24>& out);

    struct RegisterLoad {
        LoadFunction function;
        const u8* data;
        u32 stride;
        u32 input_register;
    };

    struct ConstantLoad {
        const Common::Vec4<f24>* value;
        u32 input_register;
    };

    std::array<RegisterLoad, 16> register_loads;
    u32 num_register_loads = 0;
    std::array<ConstantLoad, 16> constant_loads;
    u32 num_constant_loads = 0;
    u32 first_vertex = 0;

    Memory::MemorySystem& memory;
    std::array<u32, 16> vertex_attribute_sources;
    std::array<u32, 16> vertex_attribute_strides{};
    std::array<PipelineRegs::VertexAttributeFormat, 16> vertex_attribute_formats;
    std::array<u32, 16> vertex_attribute_elements{};
    std::array<bool, 16> vertex_attribute_is_default;
    int num_total_attributes = 0;
};

} // namespace Pica
