// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include "common/common_funcs.h"
#include "common/vector_math.h"
#include "video_core/pica_types.h"

namespace Pica {

struct RasterizerRegs;

using AttributeBuffer = std::array<Common::Vec4<f24>, 16>;

struct OutputVertex {
    OutputVertex() = default;

    Common::Vec4<f24> pos;
    Common::Vec4<f24> quat;
    Common::Vec4<f24> color;
    Common::Vec2<f24> tc0;
    Common::Vec2<f24> tc1;
    f24 tc0_w;
    INSERT_PADDING_WORDS(1);
    Common::Vec3<f24> view;
    INSERT_PADDING_WORDS(1);
    Common::Vec2<f24> tc2;

private:
    template <class Archive>
    void serialize(Archive& ar, const u32) {
        ar & pos;
        ar & quat;
        ar & color;
        ar & tc0;
        ar & tc1;
        ar & tc0_w;
        ar & view;
        ar & tc2;
    }
    friend class boost::serialization::access;
};
static_assert(std::is_trivial_v<OutputVertex>, "Structure is not POD");
static_assert(sizeof(OutputVertex) == 24 * sizeof(f32), "OutputVertex has invalid size");

/// Represents where each OutputVertex component comes from, decoded once from GPUREG_SH_OUTMAP_Oi
class OutputVertexMap {
public:
    OutputVertexMap() = default;
    explicit OutputVertexMap(const RasterizerRegs& regs);

    OutputVertex Make(const AttributeBuffer& output) const {
        OutputVertex vertex;
        Make(output, vertex);
        return vertex;
    }

    void Make(const AttributeBuffer& output, OutputVertex& vertex) const;

private:
    static constexpr std::size_t NUM_COMPONENTS = sizeof(OutputVertex) / sizeof(f24);

    struct RegisterCopy {
        u8 group;
        u8 output_register;
    };
    struct ComponentCopy {
        u8 component;
        u8 output_component;
    };

    std::array<RegisterCopy, NUM_COMPONENTS / 4> register_copies;
    u32 num_register_copies = 0;
    std::array<ComponentCopy, NUM_COMPONENTS> component_copies;
    u32 num_component_copies = 0;
};

} // namespace Pica
