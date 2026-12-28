// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <cstring>
#include "video_core/pica/output_vertex.h"
#include "video_core/pica/regs_rasterizer.h"

namespace Pica {

OutputVertexMap::OutputVertexMap(const RasterizerRegs& regs) {
    constexpr u8 SOURCE_ONE = 0xFF;

    // Attributes can be used without being set in GPUREG_SH_OUTMAP_Oi
    // Hardware tests have shown that they are initialized to 1 in this case.
    std::array<u8, 32> sources;
    sources.fill(SOURCE_ONE);

    const u32 num_attributes = regs.vs_output_total & 7;
    for (u32 attrib = 0; attrib < num_attributes; ++attrib) {
        const auto output_register_map = regs.vs_output_attributes[attrib];
        sources[output_register_map.map_x] = static_cast<u8>(attrib * 4 + 0);
        sources[output_register_map.map_y] = static_cast<u8>(attrib * 4 + 1);
        sources[output_register_map.map_z] = static_cast<u8>(attrib * 4 + 2);
        sources[output_register_map.map_w] = static_cast<u8>(attrib * 4 + 3);
    }

    for (u32 group = 0; group < NUM_COMPONENTS / 4; ++group) {
        const u8* group_sources = &sources[group * 4];
        const u8 first = group_sources[0];
        if (first != SOURCE_ONE && first % 4 == 0 && group_sources[1] == first + 1 &&
            group_sources[2] == first + 2 && group_sources[3] == first + 3) {
            register_copies[num_register_copies++] = {static_cast<u8>(group),
                                                      static_cast<u8>(first / 4)};
            continue;
        }
        for (u32 i = 0; i < 4; ++i) {
            const u8 source = group_sources[i];
            if (source != SOURCE_ONE) {
                component_copies[num_component_copies++] = {static_cast<u8>(group * 4 + i), source};
            }
        }
    }
}

void OutputVertexMap::Make(const AttributeBuffer& output, OutputVertex& vertex) const {
    std::array<Common::Vec4<f24>, NUM_COMPONENTS / 4> groups;
    groups.fill(Common::Vec4<f24>{f24::One(), f24::One(), f24::One(), f24::One()});
    for (u32 i = 0; i < num_register_copies; ++i) {
        groups[register_copies[i].group] = output[register_copies[i].output_register];
    }

    f24* const components = &groups[0][0];
    const f24* const output_components = &output[0][0];
    for (u32 i = 0; i < num_component_copies; ++i) {
        components[component_copies[i].component] =
            output_components[component_copies[i].output_component];
    }

    std::memcpy(&vertex, groups.data(), sizeof(OutputVertex));

    // The hardware takes the absolute and saturates vertex colors, *before* doing interpolation
    for (u32 i = 0; i < 4; ++i) {
        const f32 c = std::fabs(vertex.color[i].ToFloat32());
        vertex.color[i] = f24::FromFloat32(c < 1.0f ? c : 1.0f);
    }
}

#define ASSERT_POS(var, pos)                                                                       \
    static_assert(offsetof(OutputVertex, var) == pos * sizeof(f24), "Semantic at wrong "           \
                                                                    "offset.")

ASSERT_POS(pos, RasterizerRegs::VSOutputAttributes::POSITION_X);
ASSERT_POS(quat, RasterizerRegs::VSOutputAttributes::QUATERNION_X);
ASSERT_POS(color, RasterizerRegs::VSOutputAttributes::COLOR_R);
ASSERT_POS(tc0, RasterizerRegs::VSOutputAttributes::TEXCOORD0_U);
ASSERT_POS(tc1, RasterizerRegs::VSOutputAttributes::TEXCOORD1_U);
ASSERT_POS(tc0_w, RasterizerRegs::VSOutputAttributes::TEXCOORD0_W);
ASSERT_POS(view, RasterizerRegs::VSOutputAttributes::VIEW_X);
ASSERT_POS(tc2, RasterizerRegs::VSOutputAttributes::TEXCOORD2_U);

#undef ASSERT_POS

} // namespace Pica
