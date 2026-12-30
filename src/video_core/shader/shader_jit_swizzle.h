// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <nihstro/shader_bytecode.h>
#include "common/common_types.h"

namespace Pica::Shader {

/// Builds a source selector as SwizzlePattern::GetRawSelector returns it, from the component of
/// each lane
constexpr u8 MakeSelector(u32 x, u32 y, u32 z, u32 w) {
    return static_cast<u8>((x << 6) | (y << 4) | (z << 2) | w);
}

constexpr u32 SelectorLane(u8 sel, u32 i) {
    return (sel >> (6 - 2 * i)) & 3;
}

inline u32 SourceLanesUsed(nihstro::Instruction instr, u32 src_num,
                           const nihstro::SwizzlePattern& swiz) {
    using nihstro::OpCode;
    switch (instr.opcode.Value().EffectiveOpCode()) {
    case OpCode::Id::ADD:
    case OpCode::Id::MUL:
    case OpCode::Id::SGE:
    case OpCode::Id::SGEI:
    case OpCode::Id::SLT:
    case OpCode::Id::SLTI:
    case OpCode::Id::FLR:
    case OpCode::Id::MAX:
    case OpCode::Id::MIN:
    case OpCode::Id::MOV:
    case OpCode::Id::MAD:
    case OpCode::Id::MADI: {
        u32 lanes = 0;
        for (u32 i = 0; i < 4; ++i) {
            lanes |= swiz.DestComponentEnabled(i) ? 1u << i : 0;
        }
        return lanes;
    }
    case OpCode::Id::DP3:
        return 0b0111;
    case OpCode::Id::DPH:
    case OpCode::Id::DPHI:
        return src_num == 1 ? 0b0111 : 0b1111;
    case OpCode::Id::EX2:
    case OpCode::Id::LG2:
    case OpCode::Id::RCP:
    case OpCode::Id::RSQ:
        return 0b0001;
    case OpCode::Id::MOVA:
    case OpCode::Id::CMP:
        return 0b0011;
    default:
        return 0b1111;
    }
}

constexpr bool SelectorMatches(u8 sel, u8 pattern, u32 lanes) {
    for (u32 i = 0; i < 4; ++i) {
        if (((lanes >> i) & 1) && SelectorLane(sel, i) != SelectorLane(pattern, i)) {
            return false;
        }
    }
    return true;
}

} // namespace Pica::Shader
