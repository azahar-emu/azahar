// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <cstring>
#include "common/alignment.h"
#include "common/logging/log.h"
#include "video_core/pica/vertex_loader.h"

namespace Pica {

VertexLoader::VertexLoader(Memory::MemorySystem& memory_, const PipelineRegs& regs)
    : memory{memory_} {
    const auto& attribute_config = regs.vertex_attributes;
    num_total_attributes = attribute_config.GetNumTotalAttributes();

    vertex_attribute_sources.fill(0xdeadbeef);

    for (u32 i = 0; i < 16; i++) {
        vertex_attribute_is_default[i] = attribute_config.IsDefaultAttribute(i);
    }

    // Setup attribute data from loaders
    for (u32 loader = 0; loader < 12; ++loader) {
        const auto& loader_config = attribute_config.attribute_loaders[loader];

        u32 offset = 0;

        // TODO: What happens if a loader overwrites a previous one's data?
        for (u32 component = 0; component < loader_config.component_count; ++component) {
            if (component >= 12) {
                LOG_ERROR(HW_GPU,
                          "Overflow in the vertex attribute loader {} trying to load component {}",
                          loader, component);
                continue;
            }

            u32 attribute_index = loader_config.GetComponent(component);
            if (attribute_index < 12) {
                offset = Common::AlignUp(offset,
                                         attribute_config.GetElementSizeInBytes(attribute_index));
                vertex_attribute_sources[attribute_index] = loader_config.data_offset + offset;
                vertex_attribute_strides[attribute_index] =
                    static_cast<u32>(loader_config.byte_count);
                vertex_attribute_formats[attribute_index] =
                    attribute_config.GetFormat(attribute_index);
                vertex_attribute_elements[attribute_index] =
                    attribute_config.GetNumElements(attribute_index);
                offset += attribute_config.GetStride(attribute_index);
            } else if (attribute_index < 16) {
                // Attribute ids 12, 13, 14 and 15 signify 4, 8, 12 and 16-byte paddings,
                // respectively
                offset = Common::AlignUp(offset, 4);
                offset += (attribute_index - 11) * 4;
            } else {
                UNREACHABLE(); // This is truly unreachable due to the number of bits for each
                               // component
            }
        }
    }
}

VertexLoader::~VertexLoader() = default;

namespace {

template <typename T, u32 Elements>
void LoadElements(const u8* source, Common::Vec4<f24>& out) {
    for (u32 comp = 0; comp < Elements; ++comp) {
        T value;
        std::memcpy(&value, source + comp * sizeof(T), sizeof(T));
        out[comp] = f24::FromFloat32(value);
    }
    for (u32 comp = Elements; comp < 4; ++comp) {
        out[comp] = comp == 3 ? f24::One() : f24::Zero();
    }
}

void CopyVector(const u8* source, Common::Vec4<f24>& out) {
    std::memcpy(out.AsArray(), source, sizeof(out));
}

template <typename T>
constexpr std::array<void (*)(const u8*, Common::Vec4<f24>&), 4> ElementLoaders = {
    LoadElements<T, 1>, LoadElements<T, 2>, LoadElements<T, 3>, LoadElements<T, 4>};

const Common::Vec4<f24> zero_vector{};

} // Anonymous namespace

bool VertexLoader::PrepareLoadToRegisters(PAddr base_address, u32 vertex_min, u32 vertex_max,
                                          const ShaderRegs& vs,
                                          const AttributeBuffer& default_attributes) {
    num_register_loads = 0;
    num_constant_loads = 0;
    first_vertex = vertex_min;
    u32 used_registers = 0;
    u32 shared_registers = 0;
    const u32 max_attribute = vs.max_input_attribute_index;
    for (u32 i = 0; i <= max_attribute; ++i) {
        RegisterLoad& load = register_loads[num_register_loads++];
        load.input_register = vs.GetRegisterForAttribute(i);
        load.stride = 0;
        load.function = CopyVector;
        shared_registers |= used_registers & (1u << load.input_register);
        used_registers |= 1u << load.input_register;
        if (i >= static_cast<u32>(num_total_attributes)) {
            load.data = reinterpret_cast<const u8*>(&zero_vector);
            ++num_constant_loads;
            continue;
        }
        if (vertex_attribute_is_default[i]) {
            load.data = reinterpret_cast<const u8*>(&default_attributes[i]);
            ++num_constant_loads;
            continue;
        }
        const u32 elements = vertex_attribute_elements[i];
        if (elements == 0) {
            LOG_ERROR(HW_GPU, "Vertex retention unimplemented");
            load.data = reinterpret_cast<const u8*>(&zero_vector);
            ++num_constant_loads;
            continue;
        }

        const auto format = vertex_attribute_formats[i];
        u32 element_size = 4;
        switch (format) {
        case PipelineRegs::VertexAttributeFormat::BYTE:
            load.function = ElementLoaders<s8>[elements - 1];
            element_size = 1;
            break;
        case PipelineRegs::VertexAttributeFormat::UBYTE:
            load.function = ElementLoaders<u8>[elements - 1];
            element_size = 1;
            break;
        case PipelineRegs::VertexAttributeFormat::SHORT:
            load.function = ElementLoaders<s16>[elements - 1];
            element_size = 2;
            break;
        case PipelineRegs::VertexAttributeFormat::FLOAT:
            load.function = ElementLoaders<f32>[elements - 1];
            break;
        }

        const u32 stride = vertex_attribute_strides[i];
        const u64 first =
            u64{base_address} + vertex_attribute_sources[i] + u64{stride} * vertex_min;
        const u64 end = u64{base_address} + vertex_attribute_sources[i] + u64{stride} * vertex_max +
                        elements * element_size;
        if (end > 0xFFFFFFFF) {
            return false;
        }
        auto ref = memory.GetPhysicalRef(static_cast<PAddr>(first));
        if (!ref || end - first > ref.GetSize()) {
            return false;
        }
        load.data = ref.GetPtr();
        load.stride = stride;
    }

    if (num_constant_loads == 0) {
        return true;
    }

    // An attribute that is the same for every vertex is loaded once per input buffer, unless
    // another attribute goes to the same register
    num_constant_loads = 0;
    u32 num_vertex_loads = 0;
    for (u32 i = 0; i < num_register_loads; ++i) {
        const RegisterLoad& load = register_loads[i];
        if (load.function == CopyVector && (shared_registers & (1u << load.input_register)) == 0) {
            constant_loads[num_constant_loads++] = {
                reinterpret_cast<const Common::Vec4<f24>*>(load.data), load.input_register};
        } else {
            register_loads[num_vertex_loads++] = load;
        }
    }
    num_register_loads = num_vertex_loads;
    return true;
}

void VertexLoader::LoadVertex(PAddr base_address, u32 index, u32 vertex, AttributeBuffer& input,
                              AttributeBuffer& input_default_attributes) const {
    for (s32 i = 0; i < num_total_attributes; ++i) {
        // Load the default attribute if we're configured to do so
        if (vertex_attribute_is_default[i]) {
            input[i] = input_default_attributes[i];
            continue;
        }

        // TODO(yuriks): In this case, no data gets loaded and the vertex
        // remains with the last value it had. This isn't currently maintained
        // as global state, however, and so won't work in Citra yet.
        if (vertex_attribute_elements[i] == 0) {
            LOG_ERROR(HW_GPU, "Vertex retention unimplemented");
            continue;
        }

        // Load per-vertex data from the loader arrays
        const PAddr source_addr =
            base_address + vertex_attribute_sources[i] + vertex_attribute_strides[i] * vertex;

        switch (vertex_attribute_formats[i]) {
        case PipelineRegs::VertexAttributeFormat::BYTE:
            LoadAttribute<s8>(source_addr, i, input);
            break;
        case PipelineRegs::VertexAttributeFormat::UBYTE:
            LoadAttribute<u8>(source_addr, i, input);
            break;
        case PipelineRegs::VertexAttributeFormat::SHORT:
            LoadAttribute<s16>(source_addr, i, input);
            break;
        case PipelineRegs::VertexAttributeFormat::FLOAT:
            LoadAttribute<f32>(source_addr, i, input);
            break;
        }

        // Default attribute values set if array elements have < 4 components. This
        // is *not* carried over from the default attribute settings even if they're
        // enabled for this attribute.
        for (u32 comp = vertex_attribute_elements[i]; comp < 4; comp++) {
            input[i][comp] = comp == 3 ? f24::One() : f24::Zero();
        }
    }
}

} // namespace Pica
