// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "common/arch.h"
#if CITRA_ARCH(arm64)

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <memory>
#include <nihstro/shader_bytecode.h>
#include "common/aarch64/cpu_detect.h"
#include "common/aarch64/oaknut_abi.h"
#include "common/aarch64/oaknut_util.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/vector_math.h"
#include "video_core/pica/shader_unit.h"
#include "video_core/pica_types.h"
#include "video_core/shader/shader.h"
#include "video_core/shader/shader_jit_a64_compiler.h"
#include "video_core/shader/shader_jit_swizzle.h"

using namespace Common::A64;
using namespace oaknut;
using namespace oaknut::util;

using nihstro::DestRegister;
using nihstro::RegisterType;

namespace Pica::Shader {

typedef void (JitShader::*JitFunction)(Instruction instr);

const std::array<JitFunction, 64> instr_table = {
    &JitShader::Compile_ADD,    // add
    &JitShader::Compile_DP3,    // dp3
    &JitShader::Compile_DP4,    // dp4
    &JitShader::Compile_DPH,    // dph
    &JitShader::Compile_DST,    // dst
    &JitShader::Compile_EX2,    // ex2
    &JitShader::Compile_LG2,    // lg2
    &JitShader::Compile_LIT,    // lit
    &JitShader::Compile_MUL,    // mul
    &JitShader::Compile_SGE,    // sge
    &JitShader::Compile_SLT,    // slt
    &JitShader::Compile_FLR,    // flr
    &JitShader::Compile_MAX,    // max
    &JitShader::Compile_MIN,    // min
    &JitShader::Compile_RCP,    // rcp
    &JitShader::Compile_RSQ,    // rsq
    nullptr,                    // unknown
    nullptr,                    // unknown
    &JitShader::Compile_MOVA,   // mova
    &JitShader::Compile_MOV,    // mov
    nullptr,                    // unknown
    nullptr,                    // unknown
    nullptr,                    // unknown
    nullptr,                    // unknown
    &JitShader::Compile_DPH,    // dphi
    &JitShader::Compile_DST,    // dsti
    &JitShader::Compile_SGE,    // sgei
    &JitShader::Compile_SLT,    // slti
    nullptr,                    // unknown
    nullptr,                    // unknown
    nullptr,                    // unknown
    nullptr,                    // unknown
    &JitShader::Compile_BREAK,  // break
    &JitShader::Compile_NOP,    // nop
    &JitShader::Compile_END,    // end
    &JitShader::Compile_BREAKC, // breakc
    &JitShader::Compile_CALL,   // call
    &JitShader::Compile_CALLC,  // callc
    &JitShader::Compile_CALLU,  // callu
    &JitShader::Compile_IF,     // ifu
    &JitShader::Compile_IF,     // ifc
    &JitShader::Compile_LOOP,   // loop
    &JitShader::Compile_EMIT,   // emit
    &JitShader::Compile_SETE,   // sete
    &JitShader::Compile_JMP,    // jmpc
    &JitShader::Compile_JMP,    // jmpu
    &JitShader::Compile_CMP,    // cmp
    &JitShader::Compile_CMP,    // cmp
    &JitShader::Compile_MAD,    // madi
    &JitShader::Compile_MAD,    // madi
    &JitShader::Compile_MAD,    // madi
    &JitShader::Compile_MAD,    // madi
    &JitShader::Compile_MAD,    // madi
    &JitShader::Compile_MAD,    // madi
    &JitShader::Compile_MAD,    // madi
    &JitShader::Compile_MAD,    // madi
    &JitShader::Compile_MAD,    // mad
    &JitShader::Compile_MAD,    // mad
    &JitShader::Compile_MAD,    // mad
    &JitShader::Compile_MAD,    // mad
    &JitShader::Compile_MAD,    // mad
    &JitShader::Compile_MAD,    // mad
    &JitShader::Compile_MAD,    // mad
    &JitShader::Compile_MAD,    // mad
};

// The following is used to alias some commonly used registers:
/// Pointer to the uniform memory
constexpr XReg UNIFORMS = X9;
/// The two 32-bit VS address offset registers set by the MOVA instruction
constexpr XReg ADDROFFS_REG_0 = X10;
constexpr XReg ADDROFFS_REG_1 = X11;
/// VS loop count register (Multiplied by 16)
constexpr WReg LOOPCOUNT_REG = W12;
/// Current VS loop iteration number (we could probably use LOOPCOUNT_REG, but this quicker)
constexpr WReg LOOPCOUNT = W6;
/// Number to increment LOOPCOUNT_REG by on each loop iteration (Multiplied by 16)
constexpr WReg LOOPINC = W7;
/// Result of the previous CMP instruction for the X-component comparison
constexpr XReg COND0 = X13;
/// Result of the previous CMP instruction for the Y-component comparison
constexpr XReg COND1 = X14;
/// Pointer to the UnitState instance for the current VS unit
constexpr XReg STATE = X15;
/// Pointer to the input registers of the current vertex
constexpr XReg INPUT_BASE = X19;
/// Pointer to the output register bank in use
constexpr XReg OUTPUT_BASE = X20;
/// Host registers of the temporary registers r0 to r15
constexpr std::array<QReg, 16> TEMPORARY_REGS = {Q16, Q17, Q18, Q19, Q20, Q21, Q22, Q23,
                                                 Q24, Q25, Q26, Q27, Q28, Q29, Q30, Q31};
/// Scratch registers
constexpr XReg XSCRATCH0 = X4;
constexpr XReg XSCRATCH1 = X5;
constexpr QReg VSCRATCH0 = Q0;
constexpr QReg VSCRATCH1 = Q4;
constexpr QReg VSCRATCH2 = Q15;
/// Loaded with the first swizzled source register, otherwise can be used as a scratch register
constexpr QReg SRC1 = Q1;
/// Loaded with the second swizzled source register, otherwise can be used as a scratch register
constexpr QReg SRC2 = Q2;
/// Loaded with the third swizzled source register, otherwise can be used as a scratch register
constexpr QReg SRC3 = Q3;
/// Constant vector of [1.0f, 1.0f, 1.0f, 1.0f], used to efficiently set a vector to one
constexpr QReg ONE = Q14;

// State registers that must not be modified by external functions calls
// Scratch registers, e.g., SRC1 and VSCRATCH0, have to be saved on the side if needed
static const std::bitset<64> persistent_regs =
    BuildRegSet({// Pointers to register blocks
                 UNIFORMS, STATE, INPUT_BASE, OUTPUT_BASE,
                 // Temporary registers
                 Q16, Q17, Q18, Q19, Q20, Q21, Q22, Q23, Q24, Q25, Q26, Q27, Q28, Q29, Q30, Q31,
                 // Cached registers
                 ADDROFFS_REG_0, ADDROFFS_REG_1, LOOPCOUNT_REG, COND0, COND1,
                 // Constants
                 ONE,
                 // Loop variables
                 LOOPCOUNT, LOOPINC,
                 // Link Register
                 X30});

/// Stack frame of the compiled program. The slot at SP is left free for post-indexed pushes.
constexpr std::size_t FRAME_SIZE = 64;
/// Return offset seen by return checks in the main routine
constexpr std::size_t FRAME_RETURN_OFFSET = 16;

constexpr std::size_t FRAME_COPY = 24;
constexpr std::size_t FRAME_REMAINING = 32;
constexpr std::size_t FRAME_ENTRY = 40;
constexpr std::size_t FRAME_OUTPUT = 48;
constexpr std::size_t FRAME_OUTPUT_MASK = 56;

constexpr std::size_t REGISTER_SIZE = sizeof(Common::Vec4<f24>);
constexpr std::size_t REGISTER_BANK_SIZE = sizeof(AttributeBuffer);

/// Raw constant for the destination register enable mask that indicates all components are enabled
static const u8 NO_DEST_REG_MASK = 0xf;

static void LogCritical(const char* msg) {
    LOG_CRITICAL(HW_GPU, "{}", msg);
}

void JitShader::Compile_Assert(bool condition, const char* msg) {}

/**
 * Loads and swizzles a source register into the specified QReg register.
 * @param instr VS instruction, used for determining how to load the source register
 * @param src_num Number indicating which source register to load (1 = src1, 2 = src2, 3 = src3)
 * @param src_reg SourceRegister object corresponding to the source register to load
 * @param dest Destination QReg register to store the loaded, swizzled source register
 */
void JitShader::Compile_SwizzleSrc(Instruction instr, u32 src_num, SourceRegister src_reg,
                                   QReg dest) {
    XReg src_ptr = XZR;
    std::size_t src_offset;
    switch (src_reg.GetRegisterType()) {
    case RegisterType::FloatUniform:
        src_ptr = UNIFORMS;
        src_offset = Uniforms::GetFloatUniformOffset(src_reg.GetIndex());
        break;
    case RegisterType::Input:
        src_ptr = INPUT_BASE;
        src_offset = src_reg.GetIndex() * REGISTER_SIZE;
        break;
    case RegisterType::Temporary:
        src_ptr = STATE;
        src_offset = ShaderUnit::TemporaryOffset(src_reg.GetIndex());
        break;
    default:
        UNREACHABLE_MSG("Encountered unknown source register type: {}", src_reg.GetRegisterType());
        break;
    }

    const s32 src_offset_disp = static_cast<s32>(src_offset);
    ASSERT_MSG(src_offset == static_cast<std::size_t>(src_offset_disp),
               "Source register offset too large for int type");

    u32 operand_desc_id;

    const bool is_inverted =
        (0 != (instr.opcode.Value().GetInfo().subtype & OpCode::Info::SrcInversed));

    u32 address_register_index;
    u32 offset_src;

    if (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MAD ||
        instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MADI) {
        operand_desc_id = instr.mad.operand_desc_id;
        offset_src = is_inverted ? 3 : 2;
        address_register_index = instr.mad.address_register_index;
    } else {
        operand_desc_id = instr.common.operand_desc_id;
        offset_src = is_inverted ? 2 : 1;
        address_register_index = instr.common.address_register_index;
    }

    QReg src = dest;
    if (src_reg.GetRegisterType() == RegisterType::Temporary) {
        src = TEMPORARY_REGS[src_reg.GetIndex()];
    } else if (src_reg.GetRegisterType() == RegisterType::FloatUniform && src_num == offset_src &&
               address_register_index != 0) {
        XReg address_reg = XZR;
        switch (address_register_index) {
        case 1:
            address_reg = ADDROFFS_REG_0;
            break;
        case 2:
            address_reg = ADDROFFS_REG_1;
            break;
        case 3:
            address_reg = LOOPCOUNT_REG.toX();
            break;
        default:
            UNREACHABLE();
            break;
        }

        // On hardware, an offset in a0.x or a0.y outside -128 to 127 reads as 0, but one in
        // aL wraps. MOVA and the prologue keep a0 within the range.
        ADD(XSCRATCH0.toW(), address_reg.toW(), src_reg.GetIndex());
        AND(XSCRATCH0.toW(), XSCRATCH0.toW(), 0x7f);

        static_assert(offsetof(Uniforms, f) == 0);
        LDR(dest, src_ptr, XSCRATCH0, IndexExt::LSL, 4);
    } else {
        // Load the source
        LDR(dest, src_ptr, src_offset_disp);
    }

    const SwizzlePattern swiz = {(*swizzle_data)[operand_desc_id]};

    // Generate instructions for source register swizzling as needed
    const bool in_place = src.index() == dest.index();
    const u32 lanes = SourceLanesUsed(instr, src_num, swiz);
    const u8 sel = swiz.GetRawSelector(src_num);
    const auto matches = [&](u32 x, u32 y, u32 z, u32 w) {
        return SelectorMatches(sel, MakeSelector(x, y, z, w), lanes);
    };
    u32 lanes_moved = 0;
    for (u32 i = 0; i < 4; ++i) {
        lanes_moved += ((lanes >> i) & 1) && SelectorLane(sel, i) != i;
    }
    if (lanes_moved == 0) {
        if (!in_place) {
            MOV(dest.B16(), src.B16());
        }
    } else if (matches(0, 0, 0, 0)) {
        DUP(dest.S4(), src.Selem()[0]);
    } else if (matches(1, 1, 1, 1)) {
        DUP(dest.S4(), src.Selem()[1]);
    } else if (matches(2, 2, 2, 2)) {
        DUP(dest.S4(), src.Selem()[2]);
    } else if (matches(3, 3, 3, 3)) {
        DUP(dest.S4(), src.Selem()[3]);
    } else if (matches(0, 1, 0, 1)) {
        DUP(dest.D2(), src.Delem()[0]);
    } else if (matches(2, 3, 2, 3)) {
        DUP(dest.D2(), src.Delem()[1]);
    } else if (matches(1, 0, 3, 2)) {
        REV64(dest.S4(), src.S4());
    } else if (matches(1, 2, 3, 0)) {
        EXT(dest.B16(), src.B16(), src.B16(), 4);
    } else if (matches(2, 3, 0, 1)) {
        EXT(dest.B16(), src.B16(), src.B16(), 8);
    } else if (matches(3, 0, 1, 2)) {
        EXT(dest.B16(), src.B16(), src.B16(), 12);
    } else if (matches(0, 0, 1, 1)) {
        ZIP1(dest.S4(), src.S4(), src.S4());
    } else if (matches(2, 2, 3, 3)) {
        ZIP2(dest.S4(), src.S4(), src.S4());
    } else if (matches(0, 2, 0, 2)) {
        UZP1(dest.S4(), src.S4(), src.S4());
    } else if (matches(1, 3, 1, 3)) {
        UZP2(dest.S4(), src.S4(), src.S4());
    } else if (matches(0, 0, 2, 2)) {
        TRN1(dest.S4(), src.S4(), src.S4());
    } else if (matches(1, 1, 3, 3)) {
        TRN2(dest.S4(), src.S4(), src.S4());
    } else if (lanes_moved == 1) {
        if (!in_place) {
            MOV(dest.B16(), src.B16());
        }
        for (u32 i = 0; i < 4; ++i) {
            if (((lanes >> i) & 1) && SelectorLane(sel, i) != i) {
                MOV(dest.Selem()[i], src.Selem()[SelectorLane(sel, i)]);
            }
        }
    } else {
        u8 key = 0;
        for (u32 i = 0; i < 4; ++i) {
            key |= static_cast<u8>(((lanes >> i) & 1 ? SelectorLane(sel, i) : i) << (6 - 2 * i));
        }
        LDR(VSCRATCH0, swizzle_tables[key]);
        TBL(dest.B16(), List{src.B16()}, VSCRATCH0.B16());
    }

    // If the source register should be negated, flip the negative bit using XOR
    const bool negate[] = {swiz.negate_src1, swiz.negate_src2, swiz.negate_src3};
    if (negate[src_num - 1]) {
        FNEG(dest.S4(), dest.S4());
    }
}

void JitShader::Compile_DestEnable(Instruction instr, QReg src) {
    DestRegister dest;
    u32 operand_desc_id;
    if (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MAD ||
        instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MADI) {
        operand_desc_id = instr.mad.operand_desc_id;
        dest = instr.mad.dest.Value();
    } else {
        operand_desc_id = instr.common.operand_desc_id;
        dest = instr.common.dest.Value();
    }

    SwizzlePattern swiz = {(*swizzle_data)[operand_desc_id]};

    if (dest.GetRegisterType() == RegisterType::Temporary) {
        const QReg reg = TEMPORARY_REGS[dest.GetIndex()];
        if (swiz.dest_mask == NO_DEST_REG_MASK) {
            MOV(reg.B16(), src.B16());
            return;
        }
        const int enabled = std::popcount(static_cast<u32>(swiz.dest_mask.Value()));
        if (enabled <= 2) {
            for (int i = 0; i < 4; ++i) {
                if (swiz.DestComponentEnabled(i)) {
                    MOV(reg.Selem()[i], src.Selem()[i]);
                }
            }
            return;
        }
        Compile_DestMask(swiz);
        BIT(reg.B16(), src.B16(), VSCRATCH2.B16());
        return;
    }

    if (dest.GetRegisterType() != RegisterType::Output) {
        UNREACHABLE_MSG("Encountered unknown destination register type: {}",
                        dest.GetRegisterType());
    }
    const std::size_t dest_offset_disp = dest.GetIndex() * REGISTER_SIZE;

    // If all components are enabled, write the result to the destination register
    if (swiz.dest_mask == NO_DEST_REG_MASK) {
        STR(src, OUTPUT_BASE, dest_offset_disp);
    } else {
        // Not all components are enabled, so mask the result when storing to the destination
        // register...
        ADD(XSCRATCH0, OUTPUT_BASE, dest_offset_disp);

        // Special case masked-write of contiguous elements
        if (swiz.dest_mask == 0b1000) {
            ST1(List{src.Selem()[0]}, XSCRATCH0);
            return;
        } else if (swiz.dest_mask == 0b1100) {
            ST1(List{src.Delem()[0]}, XSCRATCH0);
            return;
        } else if (swiz.dest_mask == 0b1110) {
            ST1(List{src.Delem()[0]}, XSCRATCH0, POST_INDEXED, 8);
            ST1(List{src.Selem()[2]}, XSCRATCH0);
            return;
        }

        LDR(VSCRATCH0, XSCRATCH0);
        Compile_DestMask(swiz);

        // Select between src and dst using mask
        BSL(VSCRATCH2.B16(), src.B16(), VSCRATCH0.B16());

        // Store dest back to memory
        STR(VSCRATCH2, XSCRATCH0);
    }
}

void JitShader::Compile_DestMask(SwizzlePattern swiz) {
    {
        // MOVI encodes a 64-bit value into an 8-bit immidiate by replicating bits
        // The 8-bit immediate "a:b:c:d:e:f:g:h" maps to the 64-bit value:
        // "aaaaaaaabbbbbbbbccccccccddddddddeeeeeeeeffffffffgggggggghhhhhhhh"
        if (((swiz.dest_mask & 0b1100) >> 2) == (swiz.dest_mask & 0b11)) {
            // Upper/Lower halfs are the same bit-pattern, broadcast the same mask to both
            // 64-bit lanes
            const u8 rep_imm = ((swiz.dest_mask & 4) ? 0b11'11'00'00 : 0) |
                               ((swiz.dest_mask & 8) ? 0b00'00'11'11 : 0);

            MOVI(VSCRATCH2.D2(), RepImm(rep_imm));
        } else if ((swiz.dest_mask & 0b0011) == 0) {
            // Upper elements are zero, create the final mask in the 64-bit lane
            const u8 rep_imm = ((swiz.dest_mask & 4) ? 0b11'11'00'00 : 0) |
                               ((swiz.dest_mask & 8) ? 0b00'00'11'11 : 0);

            MOVI(VSCRATCH2.toD(), RepImm(rep_imm));
        } else {
            // Create a 64-bit mask and widen it to 32-bits
            const u8 rep_imm = ((swiz.dest_mask & 1) ? 0b11'00'00'00 : 0) |
                               ((swiz.dest_mask & 2) ? 0b00'11'00'00 : 0) |
                               ((swiz.dest_mask & 4) ? 0b00'00'11'00 : 0) |
                               ((swiz.dest_mask & 8) ? 0b00'00'00'11 : 0);

            MOVI(VSCRATCH2.toD(), RepImm(rep_imm));

            // Widen 16->32
            ZIP1(VSCRATCH2.H8(), VSCRATCH2.H8(), VSCRATCH2.H8());
        }
    }
}

void JitShader::Compile_SanitizedMul(QReg src1, QReg src2, QReg scratch0) {
    // 0 * inf and inf * 0 in the PICA should return 0 instead of NaN. This can be implemented by
    // checking for NaNs before and after the multiplication.  If the multiplication result is NaN
    // where neither source was, this NaN was generated by a 0 * inf multiplication, and so the
    // result should be transformed to 0 to match PICA fp rules.
    FMULX(VSCRATCH0.S4(), src1.S4(), src2.S4());
    FMUL(src1.S4(), src1.S4(), src2.S4());
    CMEQ(VSCRATCH0.S4(), VSCRATCH0.S4(), src1.S4());
    AND(src1.B16(), src1.B16(), VSCRATCH0.B16());
}

void JitShader::Compile_EvaluateCondition(Instruction instr) {
    const bool refx = instr.flow_control.refx.Value();
    const bool refy = instr.flow_control.refy.Value();

    switch (instr.flow_control.op) {
    // Note: NXOR is used below to check for equality
    case Instruction::FlowControlType::Or: {
        XReg OpX = XSCRATCH0;
        if (!refx) {
            EOR(OpX, COND0, u8(refx) ^ 1);
        } else {
            OpX = COND0;
        }
        XReg OpY = XSCRATCH1;
        if (!refy) {
            EOR(OpY, COND1, u8(refy) ^ 1);
        } else {
            OpY = COND1;
        }
        ORR(XSCRATCH0, OpX, OpY);
        CMP(XSCRATCH0, 0);
        break;
    }
    // Note: TST will AND two registers and set the EQ/NE flags on the result
    case Instruction::FlowControlType::And: {
        XReg OpX = XSCRATCH0;
        if (!refx) {
            EOR(OpX, COND0, u8(refx) ^ 1);
        } else {
            OpX = COND0;
        }
        XReg OpY = XSCRATCH1;
        if (!refy) {
            EOR(OpY, COND1, u8(refy) ^ 1);
        } else {
            OpY = COND1;
        }
        TST(OpX, OpY);
        break;
    }
    case Instruction::FlowControlType::JustX:
        CMP(COND0, u8(refx) ^ 1);
        break;
    case Instruction::FlowControlType::JustY:
        CMP(COND1, u8(refy) ^ 1);
        break;
    default:
        UNREACHABLE();
        break;
    }
}

void JitShader::Compile_UniformCondition(Instruction instr) {
    const std::size_t offset = Uniforms::GetBoolUniformOffset(instr.flow_control.bool_uniform_id);
    LDRB(XSCRATCH0.toW(), UNIFORMS, offset);
    CMP(XSCRATCH0.toW(), 0);
}

std::bitset<64> JitShader::PersistentCallerSavedRegs() {
    return persistent_regs & ABI_ALL_CALLER_SAVED;
}

void JitShader::Compile_ADD(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);
    FADD(SRC1.S4(), SRC1.S4(), SRC2.S4());
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_DP3(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);

    Compile_SanitizedMul(SRC1, SRC2, VSCRATCH0);

    // Set last element to 0.0
    MOV(SRC1.Selem()[3], WZR);

    FADDP(SRC1.S4(), SRC1.S4(), SRC1.S4());
    FADDP(SRC1.toS(), SRC1.toD().S2());
    DUP(SRC1.S4(), SRC1.Selem()[0]);

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_DP4(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);

    Compile_SanitizedMul(SRC1, SRC2, VSCRATCH0);

    FADDP(SRC1.S4(), SRC1.S4(), SRC1.S4());
    FADDP(SRC1.toS(), SRC1.toD().S2());
    DUP(SRC1.S4(), SRC1.Selem()[0]);

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_DPH(Instruction instr) {
    if (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::DPHI) {
        Compile_SwizzleSrc(instr, 1, instr.common.src1i, SRC1);
        Compile_SwizzleSrc(instr, 2, instr.common.src2i, SRC2);
    } else {
        Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
        Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);
    }

    // Set 4th component to 1.0
    MOV(SRC1.Selem()[3], ONE.Selem()[0]);

    Compile_SanitizedMul(SRC1, SRC2, VSCRATCH0);

    FADDP(SRC1.S4(), SRC1.S4(), SRC1.S4());
    FADDP(SRC1.toS(), SRC1.toD().S2());
    DUP(SRC1.S4(), SRC1.Selem()[0]);

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_DST(Instruction instr) {
    if (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::DSTI) {
        Compile_SwizzleSrc(instr, 1, instr.common.src1i, SRC1);
        Compile_SwizzleSrc(instr, 2, instr.common.src2i, SRC2);
    } else {
        Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
        Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);
    }

    MOV(SRC3.B16(), SRC1.B16());
    Compile_SanitizedMul(SRC1, SRC2, VSCRATCH0);

    MOV(SRC1.Selem()[0], ONE.Selem()[0]);
    MOV(SRC1.Selem()[2], SRC3.Selem()[2]);
    MOV(SRC1.Selem()[3], SRC2.Selem()[3]);

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_EX2(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    STR(X30, SP, POST_INDEXED, -16);
    exp2_used = true;
    BL(exp2_subroutine);
    LDR(X30, SP, PRE_INDEXED, 16);
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_LG2(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    STR(X30, SP, POST_INDEXED, -16);
    log2_used = true;
    BL(log2_subroutine);
    LDR(X30, SP, PRE_INDEXED, 16);
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_LIT(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);

    // On hardware, the conditional code of w is true with a NaN, but not for x.
    // x > 0 and !(w <= 0).
    MOVI(VSCRATCH0.D2(), RepImm(0));
    FCMGT(VSCRATCH1.S4(), SRC1.S4(), VSCRATCH0.S4());
    UMOV(COND0.toW(), VSCRATCH1.Selem()[0]);
    LSR(COND0.toW(), COND0.toW(), 31);

    FCMGE(VSCRATCH1.S4(), VSCRATCH0.S4(), SRC1.S4());
    UMOV(COND1.toW(), VSCRATCH1.Selem()[3]);
    ADD(COND1.toW(), COND1.toW(), 1);

    MOV(XSCRATCH0.toW(), std::bit_cast<u32>(LIT_Y_LIMIT));
    FMOV(VSCRATCH1.toS(), XSCRATCH0.toW());
    MOV(VSCRATCH2.toS(), SRC1.Selem()[1]);
    FMINNM(VSCRATCH2.toS(), VSCRATCH2.toS(), VSCRATCH1.toS());
    FNEG(VSCRATCH1.toS(), VSCRATCH1.toS());
    FMAX(VSCRATCH2.toS(), VSCRATCH2.toS(), VSCRATCH1.toS());

    FCMGT(VSCRATCH1.S4(), VSCRATCH0.S4(), SRC1.S4());
    BIC(SRC1.B16(), SRC1.B16(), VSCRATCH1.B16());

    MOV(SRC1.Selem()[1], VSCRATCH2.Selem()[0]);
    MOV(SRC1.Selem()[2], WZR);

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_MUL(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);
    Compile_SanitizedMul(SRC1, SRC2, VSCRATCH0);
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_SGE(Instruction instr) {
    if (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::SGEI) {
        Compile_SwizzleSrc(instr, 1, instr.common.src1i, SRC1);
        Compile_SwizzleSrc(instr, 2, instr.common.src2i, SRC2);
    } else {
        Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
        Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);
    }

    FCMGE(SRC2.S4(), SRC1.S4(), SRC2.S4());
    AND(SRC2.B16(), SRC2.B16(), ONE.B16());

    Compile_DestEnable(instr, SRC2);
}

void JitShader::Compile_SLT(Instruction instr) {
    if (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::SLTI) {
        Compile_SwizzleSrc(instr, 1, instr.common.src1i, SRC1);
        Compile_SwizzleSrc(instr, 2, instr.common.src2i, SRC2);
    } else {
        Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
        Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);
    }

    FCMGT(SRC1.S4(), SRC2.S4(), SRC1.S4());
    AND(SRC1.B16(), SRC1.B16(), ONE.B16());

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_FLR(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    FRINTM(SRC1.S4(), SRC1.S4());
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_MAX(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);

    // Equivalent to (b < a) ? a : b with associated NaN caveats
    FCMGT(VSCRATCH0.S4(), SRC1.S4(), SRC2.S4());
    BIF(SRC1.B16(), SRC2.B16(), VSCRATCH0.B16());

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_MIN(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);

    // Equivalent to (a < b) ? a : b with associated NaN caveats
    FCMGT(VSCRATCH0.S4(), SRC2.S4(), SRC1.S4());
    BIF(SRC1.B16(), SRC2.B16(), VSCRATCH0.B16());

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_MOVA(Instruction instr) {
    SwizzlePattern swiz = {(*swizzle_data)[instr.common.operand_desc_id]};

    if (!swiz.DestComponentEnabled(0) && !swiz.DestComponentEnabled(1)) {
        return;
    }

    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);

    // Convert floats to integers using truncation (only care about X and Y components)
    FCVTZS(SRC1.S4(), SRC1.S4());

    // Get result
    MOV(XSCRATCH0, SRC1.Delem()[0]);

    // Handle destination enable
    if (swiz.DestComponentEnabled(0)) {
        // Move and sign-extend low 32 bits
        SXTW(ADDROFFS_REG_0, XSCRATCH0.toW());
        Compile_ClampAddressRegister(ADDROFFS_REG_0);
    }
    if (swiz.DestComponentEnabled(1)) {
        // Move and sign-extend high 32 bits
        ASR(ADDROFFS_REG_1, XSCRATCH0, 32);
        Compile_ClampAddressRegister(ADDROFFS_REG_1);
    }
}

void JitShader::Compile_ClampAddressRegister(XReg reg) {
    // An offset outside -128 to 127 reads as 0.
    ADD(XSCRATCH1.toW(), reg.toW(), 128);
    CMP(XSCRATCH1.toW(), 256);
    CSEL(reg, reg, XZR, Cond::LO);
}

void JitShader::Compile_MOV(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_RCP(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);

    // On hardware, the result of -0 is +inf.
    MOVI(VSCRATCH0.D2(), RepImm(0));
    FADD(SRC1.toS(), SRC1.toS(), VSCRATCH0.toS());

    // FRECPE can be pretty inaccurate
    // FRECPE(1.0f) = 0.99805f != 1.0f
    // FRECPE(SRC1.S4(), SRC1.S4());
    // Just do an exact 1.0f / N
    FDIV(SRC1.toS(), ONE.toS(), SRC1.toS());

    DUP(SRC1.S4(), SRC1.Selem()[0]); // XYWZ -> XXXX
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_RSQ(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);

    // On hardware, the result of -0 is +inf.
    MOVI(VSCRATCH0.D2(), RepImm(0));
    FADD(SRC1.toS(), SRC1.toS(), VSCRATCH0.toS());

    // FRSQRTE can be pretty inaccurate
    // FRSQRTE(8.0f) = 0.35254f != 0.3535533845
    // FRSQRTE(SRC1.S4(), SRC1.S4());
    // Just do an exact 1.0f / sqrt(N)
    FSQRT(SRC1.toS(), SRC1.toS());
    FDIV(SRC1.toS(), ONE.toS(), SRC1.toS());

    DUP(SRC1.S4(), SRC1.Selem()[0]); // XYWZ -> XXXX
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_NOP(Instruction instr) {}

void JitShader::Compile_END(Instruction instr) {
    B(end_handler);
}

void JitShader::Compile_EndHandler() {
    l(end_handler);

    // END can be reached inside a subroutine or a nested loop, so restore the stack pointer
    LDR(XSCRATCH0, STATE, u32(offsetof(ShaderUnit, jit_stack_pointer)));
    ADD(SP, XSCRATCH0, 0);

    // Copy the output registers of output_mask to the next attributes of the vertex output
    Label copy_done;
    LDR(X2, SP, FRAME_OUTPUT);
    CBZ(X2, copy_done);
    LDR(X1, SP, FRAME_COPY);
    BR(X1);

    // A mask without gaps (bits 0 to n-1) enters this copy at register n-1
    for (s32 reg = 15; reg >= 0; --reg) {
        if (reg == 15) {
            l(copy_dense);
        }
        LDR(VSCRATCH0, OUTPUT_BASE, reg * REGISTER_SIZE);
        STR(VSCRATCH0, X2, reg * REGISTER_SIZE);
    }
    B(copy_done);

    l(copy_sparse);
    Label copy_loop;
    LDR(W0, SP, FRAME_OUTPUT_MASK);
    l(copy_loop);
    RBIT(W1, W0);
    CLZ(W1, W1);
    LDR(VSCRATCH0, OUTPUT_BASE, X1, IndexExt::LSL, 4);
    STR(VSCRATCH0, X2, POST_INDEXED, REGISTER_SIZE);
    SUB(W1, W0, 1);
    AND(W0, W0, W1);
    CBNZ(W0, copy_loop);
    l(copy_done);

    Label batch_done;
    LDR(X0, SP, FRAME_REMAINING);
    SUBS(X0, X0, 1);
    STR(X0, SP, FRAME_REMAINING);
    B(Cond::EQ, batch_done);
    ADD(INPUT_BASE, INPUT_BASE, REGISTER_BANK_SIZE);
    LDR(X0, SP, FRAME_OUTPUT);
    ADD(X0, X0, REGISTER_BANK_SIZE);
    STR(X0, SP, FRAME_OUTPUT);
    LDR(X0, SP, FRAME_ENTRY);
    BR(X0);

    l(batch_done);

    Compile_StoreTemporaries();

    // Save conditional code
    STRB(COND0.toW(), STATE, u32(offsetof(ShaderUnit, conditional_code[0])));
    STRB(COND1.toW(), STATE, u32(offsetof(ShaderUnit, conditional_code[1])));

    // Save address/loop registers
    STP(ADDROFFS_REG_0.toW(), ADDROFFS_REG_1.toW(), STATE,
        u32(offsetof(ShaderUnit, address_registers)));
    STR(LOOPCOUNT_REG.toW(), STATE, u32(offsetof(ShaderUnit, address_registers[2])));

    ABI_PopRegisters(*this, ABI_ALL_CALLEE_SAVED, FRAME_SIZE);
    RET();
}

void JitShader::Compile_LoadOutputBase() {
    LDRB(XSCRATCH0.toW(), STATE, ShaderUnit::OutputBankOffset());
    ADD(OUTPUT_BASE, STATE, ShaderUnit::OutputOffset(0));
    ADD(OUTPUT_BASE, OUTPUT_BASE, XSCRATCH0, AddSubShift::LSL,
        std::countr_zero(ShaderUnit::OutputBankSize));
}

void JitShader::Compile_LoadTemporaries() {
    for (u32 i = 0; i < TEMPORARY_REGS.size(); i += 2) {
        LDP(TEMPORARY_REGS[i], TEMPORARY_REGS[i + 1], STATE, ShaderUnit::TemporaryOffset(i));
    }
}

void JitShader::Compile_StoreTemporaries() {
    for (u32 i = 0; i < TEMPORARY_REGS.size(); i += 2) {
        STP(TEMPORARY_REGS[i], TEMPORARY_REGS[i + 1], STATE, ShaderUnit::TemporaryOffset(i));
    }
}

void JitShader::Compile_BREAK(Instruction instr) {
    Compile_Assert(loop_depth, "BREAK must be inside a LOOP");
    if (loop_depth) {
        ASSERT(!loop_break_labels.empty());
        B(loop_break_labels.back());
    }
}

void JitShader::Compile_BREAKC(Instruction instr) {
    Compile_Assert(loop_depth, "BREAKC must be inside a LOOP");
    if (loop_depth) {
        Compile_EvaluateCondition(instr);
        ASSERT(!loop_break_labels.empty());
        B(Cond::NE, loop_break_labels.back());
    }
}

void JitShader::Compile_CALL(Instruction instr) {
    // Push offset of the return and link-register
    MOV(XSCRATCH0, instr.flow_control.dest_offset + instr.flow_control.num_instructions);
    STP(XSCRATCH0, X30, SP, POST_INDEXED, -16);

    // Call the subroutine
    BL(instruction_labels[instr.flow_control.dest_offset]);

    // Restore the link-register
    // Skip over the return offset that's on the stack
    LDP(XZR, X30, SP, PRE_INDEXED, 16);
}

void JitShader::Compile_CALLC(Instruction instr) {
    Compile_EvaluateCondition(instr);
    Label b;
    B(Cond::EQ, b);
    Compile_CALL(instr);
    l(b);
}

void JitShader::Compile_CALLU(Instruction instr) {
    Compile_UniformCondition(instr);
    Label b;
    B(Cond::EQ, b);
    Compile_CALL(instr);
    l(b);
}

void JitShader::Compile_CMP(Instruction instr) {
    using Op = Instruction::Common::CompareOpType::Op;
    Op op_x = instr.common.compare_op.x;
    Op op_y = instr.common.compare_op.y;

    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);

    // MI/LS are used instead of LT/LE because they accurately return false for NaN.
    static constexpr Cond cmp[] = {Cond::EQ, Cond::NE, Cond::MI, Cond::LS, Cond::GT, Cond::GE};

    const bool known_x = op_x < std::size(cmp);
    const bool known_y = op_y < std::size(cmp);
    if (!known_x || !known_y) {
        LOG_ERROR(HW_GPU, "Unknown compare mode x={:x} y={:x}", static_cast<u32>(op_x),
                  static_cast<u32>(op_y));
    }

    // Compare X-component
    if (known_x) {
        FCMP(SRC1.toS(), SRC2.toS());
        CSET(COND0, cmp[op_x]);
    }

    // Compare Y-component
    if (known_y) {
        MOV(VSCRATCH0.toS(), SRC1.Selem()[1]);
        MOV(VSCRATCH1.toS(), SRC2.Selem()[1]);
        FCMP(VSCRATCH0.toS(), VSCRATCH1.toS());
        CSET(COND1, cmp[op_y]);
    }
}

void JitShader::Compile_MAD(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.mad.src1, SRC1);

    if (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MADI) {
        Compile_SwizzleSrc(instr, 2, instr.mad.src2i, SRC2);
        Compile_SwizzleSrc(instr, 3, instr.mad.src3i, SRC3);
    } else {
        Compile_SwizzleSrc(instr, 2, instr.mad.src2, SRC2);
        Compile_SwizzleSrc(instr, 3, instr.mad.src3, SRC3);
    }

    Compile_SanitizedMul(SRC1, SRC2, VSCRATCH0);
    FADD(SRC1.S4(), SRC1.S4(), SRC3.S4());

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_IF(Instruction instr) {
    Compile_Assert(instr.flow_control.dest_offset >= program_counter,
                   "Backwards if-statements not supported");
    Label l_else, l_endif;

    // Evaluate the "IF" condition
    if (instr.opcode.Value() == OpCode::Id::IFU) {
        Compile_UniformCondition(instr);
    } else if (instr.opcode.Value() == OpCode::Id::IFC) {
        Compile_EvaluateCondition(instr);
    }
    B(Cond::EQ, l_else);

    // Compile the code that corresponds to the condition evaluating as true
    Compile_Block(instr.flow_control.dest_offset);

    // If there isn't an "ELSE" condition, we are done here
    if (instr.flow_control.num_instructions == 0) {
        l(l_else);
        return;
    }

    B(l_endif);

    l(l_else);
    // This code corresponds to the "ELSE" condition
    // Comple the code that corresponds to the condition evaluating as false
    Compile_Block(instr.flow_control.dest_offset + instr.flow_control.num_instructions);

    l(l_endif);
}

void JitShader::Compile_LOOP(Instruction instr) {
    Compile_Assert(instr.flow_control.dest_offset >= program_counter,
                   "Backwards loops not supported");
    Compile_Assert(loop_depth < 1, "Nested loops may not be supported");
    if (loop_depth++) {
        const auto loop_save_regs = BuildRegSet({LOOPCOUNT_REG, LOOPINC, LOOPCOUNT});
        ABI_PushRegisters(*this, loop_save_regs);
    }

    // This decodes the fields from the integer uniform at index instr.flow_control.int_uniform_id
    const std::size_t offset = Uniforms::GetIntUniformOffset(instr.flow_control.int_uniform_id);
    LDR(LOOPCOUNT, UNIFORMS, offset);

    UBFX(LOOPCOUNT_REG, LOOPCOUNT, 8, 8); // Y-component is the start
    UBFX(LOOPINC, LOOPCOUNT, 16, 8);      // Z-component is the incrementer
    UXTB(LOOPCOUNT, LOOPCOUNT);           // X-component is iteration count
    ADD(LOOPCOUNT, LOOPCOUNT, 1);         // Iteration count is X-component + 1

    Label l_loop_start;
    l(l_loop_start);

    loop_break_labels.emplace_back(Label());
    Compile_Block(instr.flow_control.dest_offset + 1);
    ADD(LOOPCOUNT_REG, LOOPCOUNT_REG, LOOPINC); // Increment LOOPCOUNT_REG by Z-component
    SUBS(LOOPCOUNT, LOOPCOUNT, 1);              // Increment loop count by 1
    B(Cond::NE, l_loop_start);                  // Loop if not equal

    l(loop_break_labels.back());
    loop_break_labels.pop_back();

    if (--loop_depth) {
        const auto loop_save_regs = BuildRegSet({LOOPCOUNT_REG, LOOPINC, LOOPCOUNT});
        ABI_PopRegisters(*this, loop_save_regs);
    }
}

void JitShader::Compile_JMP(Instruction instr) {
    if (instr.opcode.Value() == OpCode::Id::JMPC) {
        Compile_EvaluateCondition(instr);
    } else if (instr.opcode.Value() == OpCode::Id::JMPU) {
        Compile_UniformCondition(instr);
    } else {
        UNREACHABLE();
    }

    const bool inverted_condition =
        (instr.opcode.Value() == OpCode::Id::JMPU) && (instr.flow_control.num_instructions & 1);

    Label& b = instruction_labels[instr.flow_control.dest_offset];
    if (inverted_condition) {
        B(Cond::EQ, b);
    } else {
        B(Cond::NE, b);
    }
}

static void Emit(GeometryEmitter* emitter, ShaderUnit* unit) {
    emitter->Emit(unit->output[unit->output_bank]);
    unit->output_bank = !unit->output_bank;
}

void JitShader::Compile_EMIT(Instruction instr) {
    Label have_emitter, end;

    LDR(XSCRATCH0, STATE, u32(offsetof(ShaderUnit, emitter_ptr)));
    CBNZ(XSCRATCH0, have_emitter);

    ABI_PushRegisters(*this, PersistentCallerSavedRegs());
    MOVP2R(ABI_PARAM1, reinterpret_cast<const void*>("Execute EMIT on VS"));
    CallFarFunction(*this, LogCritical);
    ABI_PopRegisters(*this, PersistentCallerSavedRegs());
    B(end);

    l(have_emitter);
    ABI_PushRegisters(*this, PersistentCallerSavedRegs());
    MOV(ABI_PARAM1, XSCRATCH0);
    MOV(ABI_PARAM2, STATE);
    CallFarFunction(*this, Emit);
    ABI_PopRegisters(*this, PersistentCallerSavedRegs());
    Compile_LoadOutputBase();
    l(end);
}

void JitShader::Compile_SETE(Instruction instr) {
    Label have_emitter, end;

    LDR(XSCRATCH0, STATE, u32(offsetof(ShaderUnit, emitter_ptr)));

    CBNZ(XSCRATCH0, have_emitter);

    ABI_PushRegisters(*this, PersistentCallerSavedRegs());
    MOVP2R(ABI_PARAM1, reinterpret_cast<const void*>("Execute SETEMIT on VS"));
    CallFarFunction(*this, LogCritical);
    ABI_PopRegisters(*this, PersistentCallerSavedRegs());
    B(end);

    l(have_emitter);

    const GeometryEmitter::EmitState new_state{
        .winding = instr.setemit.winding != 0,
        .prim_emit = instr.setemit.prim_emit != 0,
        .vertex_id = static_cast<uint8_t>(instr.setemit.vertex_id),
    };
    MOV(XSCRATCH1.toW(), new_state.raw);
    STRB(XSCRATCH1.toW(), XSCRATCH0, u32(offsetof(GeometryEmitter, emit_state)));

    l(end);
}

void JitShader::Compile_Block(u32 end) {
    while (program_counter < end) {
        Compile_NextInstr();
    }
}

void JitShader::Compile_Return() {
    // Peek return offset on the stack and check if we're at that offset
    LDR(XSCRATCH0, SP, 16);
    CMP(XSCRATCH0.toW(), program_counter);

    // If so, jump back to before CALL
    Label b;
    B(Cond::NE, b);
    RET();
    l(b);
}

void JitShader::Compile_NextInstr() {
    if (std::binary_search(return_offsets.begin(), return_offsets.end(), program_counter)) {
        Compile_Return();
    }

    l(instruction_labels[program_counter]);

    // Always treat the last instruction of the program code as an
    // end instruction. This fixes some games such as Thunder Blade
    // or After Burner II which have malformed geo shaders without an
    // end instruction crashing the emulator due to the program counter
    // growing uncontrollably.
    // TODO(PabloMK7): Find how real HW reacts to this, most likely the
    // program counter wraps around after reaching the last instruction,
    // but more testing is needed.
    Instruction instr{};
    if (program_counter < MAX_PROGRAM_CODE_LENGTH - 1) {
        instr.hex = (*program_code)[program_counter];
    } else {
        instr.opcode.Assign(OpCode::Id::END);
    }
    ++program_counter;

    const OpCode::Id opcode = instr.opcode.Value();
    const auto instr_func = instr_table[static_cast<std::size_t>(opcode)];

    if (instr_func) {
        // JIT the instruction!
        ((*this).*instr_func)(instr);
    } else {
        // Unhandled instruction
        LOG_CRITICAL(HW_GPU, "Unhandled instruction: 0x{:02x} (0x{:08x})",
                     static_cast<u32>(instr.opcode.Value().EffectiveOpCode()), instr.hex);
    }
}

void JitShader::FindReturnOffsets() {
    return_offsets.clear();

    for (std::size_t offset = 0; offset < program_code->size(); ++offset) {
        Instruction instr = {(*program_code)[offset]};

        switch (instr.opcode.Value()) {
        case OpCode::Id::CALL:
        case OpCode::Id::CALLC:
        case OpCode::Id::CALLU:
            return_offsets.push_back(instr.flow_control.dest_offset +
                                     instr.flow_control.num_instructions);
            break;
        default:
            break;
        }
    }

    // Sort for efficient binary search later
    std::sort(return_offsets.begin(), return_offsets.end());
}

void JitShader::Compile(const std::array<u32, MAX_PROGRAM_CODE_LENGTH>* program_code_,
                        const std::array<u32, MAX_SWIZZLE_DATA_LENGTH>* swizzle_data_) {
    program_code = program_code_;
    swizzle_data = swizzle_data_;

    // Reset flow control state
    const std::uintptr_t program_offset = offset();
    program_counter = 0;
    loop_depth = 0;
    instruction_labels.fill(Label());

    // Find all `CALL` instructions and identify return locations
    FindReturnOffsets();

    // The return offset slot gets a dummy value, to catch any potential return checks
    // (see Compile_Return) that happen in shader main routine.
    ABI_PushRegisters(*this, ABI_ALL_CALLEE_SAVED, FRAME_SIZE);
    MVN(XSCRATCH0, XZR);
    STR(XSCRATCH0, SP, FRAME_RETURN_OFFSET);

    MOV(UNIFORMS, ABI_PARAM1);
    MOV(STATE, ABI_PARAM2);
    LDR(X0, ABI_PARAM3, offsetof(Batch, entry));
    STR(X0, SP, FRAME_ENTRY);
    LDR(X0, ABI_PARAM3, offsetof(Batch, count));
    STR(X0, SP, FRAME_REMAINING);
    LDR(X0, ABI_PARAM3, offsetof(Batch, output));
    STR(X0, SP, FRAME_OUTPUT);
    LDR(W0, ABI_PARAM3, offsetof(Batch, output_mask));
    STR(W0, SP, FRAME_OUTPUT_MASK);
    {
        // Each register of the dense copy is a load and a store, 8 bytes of code
        Label store_copy;
        ADR(X3, copy_sparse);
        ADD(W1, W0, 1);
        TST(W0, W1);
        B(Cond::NE, store_copy);
        CLZ(W1, W0);
        SUB(W1, W1, 16);
        ADR(X3, copy_dense);
        ADD(X3, X3, X1, AddSubShift::LSL, 3);
        l(store_copy);
        STR(X3, SP, FRAME_COPY);
    }
    LDR(INPUT_BASE, ABI_PARAM3, offsetof(Batch, input));
    ADD(XSCRATCH0, SP, 0);
    STR(XSCRATCH0, STATE, u32(offsetof(ShaderUnit, jit_stack_pointer)));
    Compile_LoadOutputBase();
    Compile_LoadTemporaries();

    // Load address/loop registers
    LDP(ADDROFFS_REG_0.toW(), ADDROFFS_REG_1.toW(), STATE,
        u32(offsetof(ShaderUnit, address_registers)));
    LDR(LOOPCOUNT_REG.toW(), STATE, u32(offsetof(ShaderUnit, address_registers[2])));
    Compile_ClampAddressRegister(ADDROFFS_REG_0);
    Compile_ClampAddressRegister(ADDROFFS_REG_1);

    //// Load conditional code
    LDRB(COND0.toW(), STATE, u32(offsetof(ShaderUnit, conditional_code[0])));
    LDRB(COND1.toW(), STATE, u32(offsetof(ShaderUnit, conditional_code[1])));

    // Used to set a register to one
    FMOV(ONE.S4(), FImm8(false, 7, 0));

    // Jump to start of the shader program
    LDR(X0, SP, FRAME_ENTRY);
    BR(X0);

    // Compile entire program
    Compile_Block(static_cast<u32>(program_code->size()));

    Compile_EndHandler();

    // Compile utility functions
    if (log2_used) {
        Compile_Log2(log2_subroutine);
    }
    if (exp2_used) {
        Compile_Exp2(exp2_subroutine);
    }

    while (code_vec.size() % 4 != 0) {
        dw(0);
    }
    for (auto& [selector, label] : swizzle_tables) {
        l(label);
        for (u32 i = 0; i < 4; ++i) {
            dw(0x03020100u + 0x04040404u * SelectorLane(selector, i));
        }
    }
    swizzle_tables.clear();

    // Free memory that's no longer needed
    program_code = nullptr;
    swizzle_data = nullptr;
    return_offsets.clear();
    return_offsets.shrink_to_fit();

    // Copy to executable memory
    const size_t code_size = code_vec.size() * sizeof(u32);

    code_mem = std::make_unique<oaknut::CodeBlock>(code_size);
    code_mem->unprotect();

    program = reinterpret_cast<CompiledShader*>(reinterpret_cast<std::byte*>(code_mem->ptr()) +
                                                program_offset);

    // Copy to executable memory
    std::memcpy(code_mem->ptr(), code_vec.data(), code_vec.size() * sizeof(u32));

    // Memory is ready to execute
    code_mem->protect();
    code_mem->invalidate_all();

    // code_vec is no longer needed
    code_vec.clear();
    code_vec.shrink_to_fit();
}

JitShader::JitShader() : oaknut::VectorCodeGenerator(code_vec) {}

void JitShader::Run(const ShaderSetup& setup, ShaderUnit& state, u32 offset) const {
    const Batch batch{
        .entry = reinterpret_cast<const std::byte*>(code_mem->ptr()) +
                 instruction_labels[offset].offset(),
        .input = state.input.data(),
        .output = nullptr,
        .count = 1,
        .output_mask = 0,
    };
    program(&setup.uniforms, &state, &batch);
}

void JitShader::RunBatch(const ShaderSetup& setup, ShaderUnit& state, u32 offset,
                         const AttributeBuffer* inputs, AttributeBuffer* outputs, u32 output_mask,
                         u32 count) const {
    if (count == 0) {
        return;
    }
    const Batch batch{
        .entry = reinterpret_cast<const std::byte*>(code_mem->ptr()) +
                 instruction_labels[offset].offset(),
        .input = inputs,
        .output = outputs,
        .count = count,
        .output_mask = output_mask,
    };
    program(&setup.uniforms, &state, &batch);
}

void JitShader::Compile_Log2(Label subroutine) {
    // We perform this approximation by first performing a range reduction into the range
    // [1.0, 2.0). A minimax polynomial which was fit for the function log2(x) / (x - 1) is then
    // evaluated. We multiply the result by (x - 1) then restore the result into the appropriate
    // range. Coefficients for the minimax polynomial.
    // f(x) computes approximately log2(x) / (x - 1).
    // f(x) = c4 + x * (c3 + x * (c2 + x * (c1 + x * c0)).
    oaknut::Label c0;
    // align(16);
    l(c0);
    dw(0x3d74552f);

    // align(16);
    oaknut::Label c14;
    l(c14);
    dw(0xbeee7397);
    dw(0x3fbd96dd);
    dw(0xc02153f6);
    dw(0x4038d96c);

    // align(16);
    oaknut::Label negative_infinity_vector;
    l(negative_infinity_vector);
    dw(0xff800000);
    dw(0xff800000);
    dw(0xff800000);
    dw(0xff800000);
    const void* default_qnan_vector = xptr<const void*>();
    dw(0x7fc00000);
    dw(0x7fc00000);
    dw(0x7fc00000);
    dw(0x7fc00000);

    Label input_is_nan, input_is_zero, input_out_of_range;

    // align(16);
    l(input_out_of_range);
    B(Cond::EQ, input_is_zero);
    ADR(XSCRATCH0, default_qnan_vector);
    LDR(SRC1, XSCRATCH0);
    RET();

    l(input_is_zero);
    ADR(XSCRATCH0, negative_infinity_vector);
    LDR(SRC1, XSCRATCH0);
    RET();

    // align(16);
    l(subroutine);

    // Here we handle edge cases: input in {NaN, 0, -Inf, Negative}.
    // Ordinal(n) ? 0xFFFFFFFF : 0x0
    FCMEQ(VSCRATCH0.toS(), SRC1.toS(), SRC1.toS());
    MOV(XSCRATCH0.toW(), VSCRATCH0.Selem()[0]);
    CMP(XSCRATCH0.toW(), 0);
    B(Cond::EQ, input_is_nan); // SRC1 == NaN

    // (0.0 >= n) ? 0xFFFFFFFF : 0x0
    MOV(XSCRATCH0.toW(), SRC1.Selem()[0]);
    CMP(XSCRATCH0.toW(), 0);
    B(Cond::LE, input_out_of_range); // SRC1 <= 0.0

    // Split input: SRC1=MANT[1,2) VSCRATCH1=Exponent
    MOV(XSCRATCH0.toW(), SRC1.Selem()[0]);
    MOV(XSCRATCH1.toW(), XSCRATCH0.toW());
    AND(XSCRATCH1.toW(), XSCRATCH1.toW(), 0x007fffff);
    ORR(XSCRATCH1.toW(), XSCRATCH1.toW(), 0x3f800000);
    MOV(SRC1.Selem()[0], XSCRATCH1.toW());
    //  SRC1 now contains the mantissa of the input.
    UBFX(XSCRATCH0.toW(), XSCRATCH0.toW(), 23, 8);
    SUB(XSCRATCH0.toW(), XSCRATCH0.toW(), 0x7F);
    MOV(VSCRATCH1.Selem()[0], XSCRATCH0.toW());
    UCVTF(VSCRATCH1.toS(), VSCRATCH1.toS());
    // VSCRATCH1 now contains the exponent of the input.

    ADR(XSCRATCH0, c0);
    LDR(XSCRATCH0.toW(), XSCRATCH0);
    MOV(VSCRATCH0.Selem()[0], XSCRATCH0.toW());

    // Complete computation of polynomial
    // Load C1,C2,C3,C4 into a single scratch register
    const QReg C14 = SRC2;
    ADR(XSCRATCH0, c14);
    LDR(C14, XSCRATCH0);
    FMUL(VSCRATCH0.toS(), VSCRATCH0.toS(), SRC1.toS());
    FMLA(VSCRATCH0.toS(), ONE.toS(), C14.Selem()[0]);
    FMUL(VSCRATCH0.toS(), VSCRATCH0.toS(), SRC1.toS());
    FMLA(VSCRATCH0.toS(), ONE.toS(), C14.Selem()[1]);
    FMUL(VSCRATCH0.toS(), VSCRATCH0.toS(), SRC1.toS());
    FMLA(VSCRATCH0.toS(), ONE.toS(), C14.Selem()[2]);
    FMUL(VSCRATCH0.toS(), VSCRATCH0.toS(), SRC1.toS());

    FSUB(SRC1.toS(), SRC1.toS(), ONE.toS());
    FMLA(VSCRATCH0.toS(), ONE.toS(), C14.Selem()[3]);

    FMUL(VSCRATCH0.toS(), VSCRATCH0.toS(), SRC1.toS());
    FADD(VSCRATCH1.toS(), VSCRATCH0.toS(), VSCRATCH1.toS());

    // Duplicate result across vector
    MOV(SRC1.Selem()[0], VSCRATCH1.Selem()[0]);
    l(input_is_nan);
    DUP(SRC1.S4(), SRC1.Selem()[0]);

    RET();
}

void JitShader::Compile_Exp2(Label subroutine) {
    // This approximation first performs a range reduction into the range [-0.5, 0.5). A minmax
    // polynomial which was fit for the function exp2(x) is then evaluated. We then restore the
    // result into the appropriate range.

    // align(16);
    Label input_max;
    l(input_max);
    dw(0x43010000);
    Label input_min;
    l(input_min);
    dw(0xc2fdffff);
    Label c0;
    l(c0);
    dw(0x3c5dbe69);
    Label half;
    l(half);
    dw(0x3f000000);
    Label c1;
    l(c1);
    dw(0x3d5509f9);
    Label c2;
    l(c2);
    dw(0x3e773cc5);
    Label c3;
    l(c3);
    dw(0x3f3168b3);
    Label c4;
    l(c4);
    dw(0x3f800016);

    Label ret_label;

    // align(16);
    l(subroutine);

    // Handle edge cases
    FCMP(SRC1.toS(), SRC1.toS());
    B(Cond::NE, ret_label); // branch if NaN

    // Decompose input:
    // VSCRATCH0=2^round(input)
    // SRC1=input-round(input) [-0.5, 0.5)
    // Clamp to maximum range since we shift the value directly into the exponent.
    ADR(XSCRATCH0, input_max);
    LDR(VSCRATCH0.toS(), XSCRATCH0);
    FMIN(SRC1.toS(), SRC1.toS(), VSCRATCH0.toS());

    ADR(XSCRATCH0, input_min);
    LDR(VSCRATCH0.toS(), XSCRATCH0);
    FMAX(SRC1.toS(), SRC1.toS(), VSCRATCH0.toS());

    ADR(XSCRATCH0, half);
    LDR(VSCRATCH0.toS(), XSCRATCH0);
    FSUB(VSCRATCH0.toS(), SRC1.toS(), VSCRATCH0.toS());

    FCVTNS(VSCRATCH0.toS(), VSCRATCH0.toS());
    MOV(XSCRATCH0.toW(), VSCRATCH0.Selem()[0]);
    SCVTF(VSCRATCH0.toS(), XSCRATCH0.toW());

    // VSCRATCH0 now contains input rounded to the nearest integer.
    ADD(XSCRATCH0.toW(), XSCRATCH0.toW(), 0x7F);
    FSUB(SRC1.toS(), SRC1.toS(), VSCRATCH0.toS());
    // SRC1 contains input - round(input), which is in [-0.5, 0.5).
    LSL(XSCRATCH0.toW(), XSCRATCH0.toW(), 23);
    MOV(VSCRATCH0.Selem()[0], XSCRATCH0.toW());
    // VSCRATCH0 contains 2^(round(input)).

    // Complete computation of polynomial.
    ADR(XSCRATCH1, c0);
    LDR(VSCRATCH1.toS(), XSCRATCH1);
    FMUL(VSCRATCH1.toS(), SRC1.toS(), VSCRATCH1.toS());

    ADR(XSCRATCH1, c1);
    LDR(VSCRATCH2.toS(), XSCRATCH1);
    FADD(VSCRATCH1.toS(), VSCRATCH1.toS(), VSCRATCH2.toS());
    FMUL(VSCRATCH1.toS(), VSCRATCH1.toS(), SRC1.toS());

    ADR(XSCRATCH1, c2);
    LDR(VSCRATCH2.toS(), XSCRATCH1);
    FADD(VSCRATCH1.toS(), VSCRATCH1.toS(), VSCRATCH2.toS());
    FMUL(VSCRATCH1.toS(), VSCRATCH1.toS(), SRC1.toS());

    ADR(XSCRATCH1, c3);
    LDR(VSCRATCH2.toS(), XSCRATCH1);
    FADD(VSCRATCH1.toS(), VSCRATCH1.toS(), VSCRATCH2.toS());
    FMUL(SRC1.toS(), VSCRATCH1.toS(), SRC1.toS());

    ADR(XSCRATCH1, c4);
    LDR(VSCRATCH2.toS(), XSCRATCH1);
    FADD(SRC1.toS(), VSCRATCH2.toS(), SRC1.toS());

    FMUL(SRC1.toS(), SRC1.toS(), VSCRATCH0.toS());

    // Duplicate result across vector
    l(ret_label);
    DUP(SRC1.S4(), SRC1.Selem()[0]);

    RET();
}

} // namespace Pica::Shader

#endif // CITRA_ARCH(arm64)
