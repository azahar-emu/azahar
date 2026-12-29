// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "common/arch.h"
#if CITRA_ARCH(x86_64)

#include <array>
#include <bit>
#include <numeric>
#include <optional>
#include <nihstro/shader_bytecode.h>
#include <smmintrin.h>
#include <xbyak/xbyak_util.h>
#include <xmmintrin.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/vector_math.h"
#include "common/x64/cpu_detect.h"
#include "common/x64/xbyak_abi.h"
#include "common/x64/xbyak_util.h"
#include "video_core/pica/shader_unit.h"
#include "video_core/pica_types.h"
#include "video_core/shader/shader.h"
#include "video_core/shader/shader_jit_swizzle.h"
#include "video_core/shader/shader_jit_x64_compiler.h"

using namespace Common::X64;
using namespace Xbyak::util;
using Xbyak::Label;
using Xbyak::Reg32;
using Xbyak::Reg64;
using Xbyak::Xmm;

using nihstro::DestRegister;
using nihstro::RegisterType;

static const Xbyak::util::Cpu host_caps;

namespace Pica::Shader {

typedef void (JitShader::*JitFunction)(Instruction instr);

const JitFunction instr_table[64] = {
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

// The following is used to alias some commonly used registers. Generally, RAX-RDX and XMM0-XMM3 can
// be used as scratch registers within a compiler function. The other registers have designated
// purposes, as documented below:

/// Pointer to the uniform memory
constexpr Reg64 UNIFORMS = r9;
/// The two 32-bit VS address offset registers set by the MOVA instruction
constexpr Reg64 ADDROFFS_REG_0 = r10;
constexpr Reg64 ADDROFFS_REG_1 = r11;
/// VS loop count register (Multiplied by 16)
constexpr Reg32 LOOPCOUNT_REG = r12d;
/// Current VS loop iteration number (we could probably use LOOPCOUNT_REG, but this quicker)
constexpr Reg32 LOOPCOUNT = esi;
/// Number to increment LOOPCOUNT_REG by on each loop iteration (Multiplied by 16)
constexpr Reg32 LOOPINC = edi;
/// Result of the previous CMP instruction for the X-component comparison
constexpr Reg64 COND0 = r13;
/// Result of the previous CMP instruction for the Y-component comparison
constexpr Reg64 COND1 = r14;
/// Pointer to the ShaderUnit instance for the current VS unit
constexpr Reg64 STATE = r15;
/// Pointer to the input registers of the current vertex
constexpr Reg64 INPUT_BASE = r8;
/// Pointer to the output register bank in use
constexpr Reg64 OUTPUT_BASE = rbp;
/// SIMD scratch register
constexpr Xmm SCRATCH = xmm0;
/// Loaded with the first swizzled source register, otherwise can be used as a scratch register
constexpr Xmm SRC1 = xmm1;
/// Loaded with the second swizzled source register, otherwise can be used as a scratch register
constexpr Xmm SRC2 = xmm2;
/// Loaded with the third swizzled source register, otherwise can be used as a scratch register
constexpr Xmm SRC3 = xmm3;
/// Additional scratch register
constexpr Xmm SCRATCH2 = xmm4;
/// Registers that hold the most used temporary registers
constexpr std::array<Xmm, 9> TEMPORARY_REGS = {xmm5,  xmm6,  xmm7,  xmm8, xmm9,
                                               xmm10, xmm11, xmm12, xmm13};
/// Constant vector of [1.0f, 1.0f, 1.0f, 1.0f], used to efficiently set a vector to one
constexpr Xmm ONE = xmm14;
/// Constant vector of [-0.f, -0.f, -0.f, -0.f], used to efficiently negate a vector with XOR
constexpr Xmm NEGBIT = xmm15;

// State registers that must not be modified by external functions calls
// Scratch registers, e.g., SRC1 and SCRATCH, have to be saved on the side if needed
static const std::bitset<32> persistent_regs = BuildRegSet({
    // Pointers to register blocks
    UNIFORMS,
    STATE,
    INPUT_BASE,
    OUTPUT_BASE,
    // Cached registers
    ADDROFFS_REG_0,
    ADDROFFS_REG_1,
    LOOPCOUNT_REG,
    COND0,
    COND1,
    // Constants
    ONE,
    NEGBIT,
    // Loop variables
    LOOPCOUNT,
    LOOPINC,
    // Temporary registers
    xmm5,
    xmm6,
    xmm7,
    xmm8,
    xmm9,
    xmm10,
    xmm11,
    xmm12,
    xmm13,
});

/// Stack frame of the compiled program, below the saved registers
constexpr std::size_t FRAME_REMAINING = 0;
/// Return offset seen by return checks in the main routine
constexpr std::size_t FRAME_RETURN_OFFSET = 8;
constexpr std::size_t FRAME_ENTRY = 16;
constexpr std::size_t FRAME_OUTPUT = 24;
constexpr std::size_t FRAME_OUTPUT_MASK = 32;
constexpr std::size_t FRAME_COPY = 40;
constexpr std::size_t FRAME_SIZE = 48;

constexpr std::size_t REGISTER_SIZE = sizeof(Common::Vec4<f24>);
constexpr std::size_t REGISTER_BANK_SIZE = sizeof(AttributeBuffer);

/// Raw constant for the source register selector that indicates no swizzling is performed
static const u8 NO_SRC_REG_SWIZZLE = 0x1b;
/// Raw constant for the destination register enable mask that indicates all components are enabled
static const u8 NO_DEST_REG_MASK = 0xf;

static void LogCritical(const char* msg) {
    LOG_CRITICAL(HW_GPU, "{}", msg);
}

void JitShader::Compile_Assert(bool condition, const char* msg) {
    if (!condition) {
        ABI_PushRegistersAndAdjustStack(*this, PersistentCallerSavedRegs(), 0);
        mov(ABI_PARAM1, reinterpret_cast<std::size_t>(msg));
        CallFarFunction(*this, LogCritical);
        ABI_PopRegistersAndAdjustStack(*this, PersistentCallerSavedRegs(), 0);
    }
}

/**
 * Loads and swizzles a source register into the specified XMM register.
 * @param instr VS instruction, used for determining how to load the source register
 * @param src_num Number indicating which source register to load (1 = src1, 2 = src2, 3 = src3)
 * @param src_reg SourceRegister object corresponding to the source register to load
 * @param dest Destination XMM register to store the loaded, swizzled source register
 */
void JitShader::Compile_SwizzleSrc(Instruction instr, u32 src_num, SourceRegister src_reg,
                                   Xmm dest) {
    Reg64 src_ptr;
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

    int src_offset_disp = (int)src_offset;
    ASSERT_MSG(src_offset == static_cast<std::size_t>(src_offset_disp),
               "Source register offset too large for int type");

    u32 operand_desc_id;
    if (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MAD ||
        instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MADI) {
        operand_desc_id = instr.mad.operand_desc_id;
    } else {
        operand_desc_id = instr.common.operand_desc_id;
    }
    const SwizzlePattern swiz = {(*swizzle_data)[operand_desc_id]};
    const bool negate[] = {swiz.negate_src1, swiz.negate_src2, swiz.negate_src3};

    // Selector component order needs to be reversed for the SHUFPS instruction
    u8 sel = swiz.GetRawSelector(src_num);
    const bool swizzled =
        !SelectorMatches(sel, NO_SRC_REG_SWIZZLE, SourceLanesUsed(instr, src_num, swiz));
    sel = ((sel & 0xc0) >> 6) | ((sel & 3) << 6) | ((sel & 0xc) << 2) | ((sel & 0x30) >> 2);

    if (src_reg.GetRegisterType() == RegisterType::Temporary) {
        if (const auto reg = TemporaryReg(src_reg.GetIndex())) {
            if (!swizzled) {
                movaps(dest, *reg);
            } else if (host_caps.has(Cpu::tAVX)) {
                vpermilps(dest, *reg, sel);
            } else {
                movaps(dest, *reg);
                shufps(dest, dest, sel);
            }
            if (negate[src_num - 1]) {
                xorps(dest, NEGBIT);
            }
            return;
        }
    }

    const bool is_inverted =
        (0 != (instr.opcode.Value().GetInfo().subtype & OpCode::Info::SrcInversed));

    u32 address_register_index;
    u32 offset_src;

    if (instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MAD ||
        instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MADI) {
        offset_src = is_inverted ? 3 : 2;
        address_register_index = instr.mad.address_register_index;
    } else {
        offset_src = is_inverted ? 2 : 1;
        address_register_index = instr.common.address_register_index;
    }

    const bool indexed = src_reg.GetRegisterType() == RegisterType::FloatUniform &&
                         src_num == offset_src && address_register_index != 0;
    if (indexed) {
        Xbyak::Reg64 address_reg;
        switch (address_register_index) {
        case 1:
            address_reg = ADDROFFS_REG_0;
            break;
        case 2:
            address_reg = ADDROFFS_REG_1;
            break;
        case 3:
            address_reg = LOOPCOUNT_REG.cvt64();
            break;
        default:
            UNREACHABLE();
            break;
        }
        // On hardware, an offset in a0.x or a0.y outside -128 to 127 reads as 0, but one in
        // aL wraps. MOVA and the prologue keep a0 within the range.
        lea(ebx, ptr[address_reg + src_reg.GetIndex()]);
        and_(ebx, 0x7f);

        shl(ebx, 4);
    }
    const Xbyak::Address src_memory =
        indexed ? xword[src_ptr + rbx + Uniforms::GetFloatUniformOffset(0)]
                : xword[src_ptr + src_offset_disp];

    // Load the source, swizzled as needed
    if (!swizzled) {
        movaps(dest, src_memory);
    } else if (host_caps.has(Cpu::tAVX)) {
        vpermilps(dest, src_memory, sel);
    } else {
        movaps(dest, src_memory);
        shufps(dest, dest, sel);
    }

    // If the source register should be negated, flip the negative bit using XOR
    if (negate[src_num - 1]) {
        xorps(dest, NEGBIT);
    }
}

void JitShader::Compile_DestEnable(Instruction instr, Xmm src) {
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

    Reg64 dest_ptr;
    std::size_t dest_offset_disp;
    switch (dest.GetRegisterType()) {
    case RegisterType::Output:
        dest_ptr = OUTPUT_BASE;
        dest_offset_disp = dest.GetIndex() * REGISTER_SIZE;
        break;
    case RegisterType::Temporary:
        dest_ptr = STATE;
        dest_offset_disp = ShaderUnit::TemporaryOffset(dest.GetIndex());
        break;
    default:
        UNREACHABLE_MSG("Encountered unknown destination register type: {}",
                        dest.GetRegisterType());
        break;
    }

    const u8 write_mask = ((swiz.dest_mask & 1) << 3) | ((swiz.dest_mask & 8) >> 3) |
                          ((swiz.dest_mask & 2) << 1) | ((swiz.dest_mask & 4) >> 1);

    if (dest.GetRegisterType() == RegisterType::Temporary) {
        if (const auto reg = TemporaryReg(dest.GetIndex())) {
            if (write_mask == 0b1111) {
                movaps(*reg, src);
            } else if (write_mask == 0b0001) {
                movss(*reg, src);
            } else if (write_mask == 0b0011) {
                movsd(*reg, src);
            } else {
#if !defined(CITRA_HAS_SSE42)
                if (host_caps.has(Cpu::tSSE41)) {
#endif
                    blendps(*reg, src, write_mask);
#if !defined(CITRA_HAS_SSE42)
                } else {
                    movaps(SCRATCH, *reg);
                    movaps(SCRATCH2, src);
                    unpckhps(SCRATCH2, SCRATCH);
                    unpcklps(SCRATCH, src);
                    const u8 shuf = ((swiz.DestComponentEnabled(0) ? 1 : 0) << 0) |
                                    ((swiz.DestComponentEnabled(1) ? 3 : 2) << 2) |
                                    ((swiz.DestComponentEnabled(2) ? 0 : 1) << 4) |
                                    ((swiz.DestComponentEnabled(3) ? 2 : 3) << 6);
                    shufps(SCRATCH, SCRATCH2, shuf);
                    movaps(*reg, SCRATCH);
                }
#endif
            }
            return;
        }
    }

    const Xbyak::Address dest_memory = xword[dest_ptr + dest_offset_disp];

    // If all components are enabled, write the result to the destination register
    if (swiz.dest_mask == NO_DEST_REG_MASK) {
        movaps(dest_memory, src);
    } else {
        // Not all components are enabled, so mask the result when storing to the destination
        // register...

        if (write_mask == 0b0001) {
            movss(dest_memory, src);
            return;
        } else if (write_mask == 0b0011) {
            movsd(dest_memory, src);
            return;
        }

        if (host_caps.has(Cpu::tAVX512F | Cpu::tAVX512VL | Cpu::tAVX512DQ)) {
            // Masked write
            mov(cx, write_mask);
            kmovb(k1, ecx);
            vmovaps(dest_memory | k1, src);
            return;
        }

        // Load dest memory, blend it with incoming values, and write it back
        movaps(SCRATCH, dest_memory);
#if !defined(CITRA_HAS_SSE42)
        if (host_caps.has(Cpu::tSSE41)) {
#endif
            blendps(SCRATCH, src, write_mask);
#if !defined(CITRA_HAS_SSE42)
        } else {
            movaps(SCRATCH2, src);
            unpckhps(SCRATCH2, SCRATCH); // Unpack X/Y components of source and destination
            unpcklps(SCRATCH, src);      // Unpack Z/W components of source and destination

            // Compute selector to selectively copy source components to destination for SHUFPS
            // instruction
            u8 sel = ((swiz.DestComponentEnabled(0) ? 1 : 0) << 0) |
                     ((swiz.DestComponentEnabled(1) ? 3 : 2) << 2) |
                     ((swiz.DestComponentEnabled(2) ? 0 : 1) << 4) |
                     ((swiz.DestComponentEnabled(3) ? 2 : 3) << 6);
            shufps(SCRATCH, SCRATCH2, sel);
        }
#endif

        // Store dest back to memory
        movaps(dest_memory, SCRATCH);
    }
}

void JitShader::Compile_SanitizedMul(Xmm src1, Xmm src2, Xmm scratch) {
    // 0 * inf and inf * 0 in the PICA should return 0 instead of NaN. This can be implemented by
    // checking for NaNs before and after the multiplication.  If the multiplication result is NaN
    // where neither source was, this NaN was generated by a 0 * inf multiplication, and so the
    // result should be transformed to 0 to match PICA fp rules.

    if (host_caps.has(Cpu::tAVX512F | Cpu::tAVX512VL | Cpu::tAVX512DQ)) {
        vmulps(scratch, src1, src2);

        // Mask of any NaN values found in the result
        const Xbyak::Opmask zero_mask = k1;
        vcmpunordps(zero_mask, scratch, scratch);

        // Mask of any non-NaN inputs producing NaN results
        vcmpordps(zero_mask | zero_mask, src1, src2);

        knotb(zero_mask, zero_mask);
        vmovaps(src1 | zero_mask | T_z, scratch);

        return;
    }

    // Set scratch to mask of (src1 != NaN and src2 != NaN)
    if (host_caps.has(Cpu::tAVX)) {
        vcmpordps(scratch, src1, src2);
    } else {
        movaps(scratch, src1);
        cmpordps(scratch, src2);
    }

    mulps(src1, src2);

    // Set src2 to mask of (result == NaN)
    if (host_caps.has(Cpu::tAVX)) {
        vcmpunordps(src2, src2, src1);
    } else {
        movaps(src2, src1);
        cmpunordps(src2, src2);
    }

    // Clear components where scratch != src2 (i.e. if result is NaN where neither source was NaN)
    xorps(scratch, src2);
    andps(src1, scratch);
}

void JitShader::Compile_EvaluateCondition(Instruction instr) {
    // Note: NXOR is used below to check for equality
    switch (instr.flow_control.op) {
    case Instruction::FlowControlType::Or:
        mov(al, COND0.cvt8());
        mov(bl, COND1.cvt8());
        xor_(al, (instr.flow_control.refx.Value() ^ 1));
        xor_(bl, (instr.flow_control.refy.Value() ^ 1));
        or_(al, bl);
        break;

    case Instruction::FlowControlType::And:
        mov(al, COND0.cvt8());
        mov(bl, COND1.cvt8());
        xor_(al, (instr.flow_control.refx.Value() ^ 1));
        xor_(bl, (instr.flow_control.refy.Value() ^ 1));
        and_(al, bl);
        break;

    case Instruction::FlowControlType::JustX:
        mov(al, COND0.cvt8());
        xor_(al, (instr.flow_control.refx.Value() ^ 1));
        break;

    case Instruction::FlowControlType::JustY:
        mov(al, COND1.cvt8());
        xor_(al, (instr.flow_control.refy.Value() ^ 1));
        break;
    }
}

void JitShader::Compile_UniformCondition(Instruction instr) {
    std::size_t offset = Uniforms::GetBoolUniformOffset(instr.flow_control.bool_uniform_id);
    cmp(byte[UNIFORMS + offset], 0);
}

std::bitset<32> JitShader::PersistentCallerSavedRegs() {
    return persistent_regs & ABI_ALL_CALLER_SAVED;
}

void JitShader::Compile_ADD(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);
    addps(SRC1, SRC2);
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_DP3(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);

    Compile_SanitizedMul(SRC1, SRC2, SCRATCH);

    if (host_caps.has(Cpu::tAVX)) {
        vshufps(SRC3, SRC1, SRC1, _MM_SHUFFLE(2, 2, 2, 2));
        vshufps(SRC2, SRC1, SRC1, _MM_SHUFFLE(1, 1, 1, 1));
        vshufps(SRC1, SRC1, SRC1, _MM_SHUFFLE(0, 0, 0, 0));
    } else {
        movaps(SRC2, SRC1);
        shufps(SRC2, SRC2, _MM_SHUFFLE(1, 1, 1, 1));

        movaps(SRC3, SRC1);
        shufps(SRC3, SRC3, _MM_SHUFFLE(2, 2, 2, 2));

        shufps(SRC1, SRC1, _MM_SHUFFLE(0, 0, 0, 0));
    }

    addps(SRC1, SRC2);
    addps(SRC1, SRC3);

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_DP4(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);

    Compile_SanitizedMul(SRC1, SRC2, SCRATCH);

    haddps(SRC1, SRC1);
    haddps(SRC1, SRC1);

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

#if !defined(CITRA_HAS_SSE42)
    if (host_caps.has(Cpu::tSSE41)) {
#endif
        // Set 4th component to 1.0
        blendps(SRC1, ONE, 0b1000);
#if !defined(CITRA_HAS_SSE42)
    } else {
        // Set 4th component to 1.0
        movaps(SCRATCH, SRC1);
        unpckhps(SCRATCH, ONE);  // XYZW, 1111 -> Z1__
        unpcklpd(SRC1, SCRATCH); // XYZW, Z1__ -> XYZ1
    }
#endif

    Compile_SanitizedMul(SRC1, SRC2, SCRATCH);

    haddps(SRC1, SRC1);
    haddps(SRC1, SRC1);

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

    movaps(SRC3, SRC1);
    shufps(SRC3, SRC2, _MM_SHUFFLE(3, 3, 2, 2)); // Z1, Z1, W2, W2
    Compile_SanitizedMul(SRC1, SRC2, SCRATCH);

    movss(SRC1, ONE);
    shufps(SRC1, SRC3, _MM_SHUFFLE(2, 0, 1, 0)); // 1, Y1 * Y2, Z1, W2

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_EX2(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    exp2_used = true;
    call(exp2_subroutine);
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_LG2(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    log2_used = true;
    call(log2_subroutine);
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_LIT(Instruction instr) {
    alignas(16) static constexpr std::array<u32, 4> mask_xw{0xFFFFFFFF, 0, 0, 0xFFFFFFFF};
    alignas(16) static constexpr std::array<float, 4> upper{0.f, LIT_Y_LIMIT, 0.f, 0.f};
    alignas(16) static constexpr std::array<float, 4> lower{0.f, -LIT_Y_LIMIT, 0.f, 0.f};

    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);

    // On hardware, the conditional code of w is true with a NaN, but not for x.
    // x > 0 and !(w <= 0).
    xorps(SCRATCH, SCRATCH);
    movaps(SCRATCH2, SRC1);
    cmpnleps(SCRATCH2, SCRATCH);
    movmskps(COND1.cvt32(), SCRATCH2);
    shr(COND1.cvt32(), 3);
    cmpltps(SCRATCH, SRC1);
    movmskps(COND0.cvt32(), SCRATCH);
    and_(COND0.cvt32(), 1);

    movaps(SCRATCH2, SRC1);
    mov(rax, reinterpret_cast<std::size_t>(upper.data()));
    minps(SCRATCH2, xword[rax]);
    mov(rax, reinterpret_cast<std::size_t>(lower.data()));
    maxps(SCRATCH2, xword[rax]);
    xorps(SCRATCH, SCRATCH);
    maxps(SCRATCH, SRC1);
    mov(rax, reinterpret_cast<std::size_t>(mask_xw.data()));
    andps(SCRATCH, xword[rax]);
    orps(SCRATCH, SCRATCH2);
    movaps(SRC1, SCRATCH);

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_MUL(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);
    Compile_SanitizedMul(SRC1, SRC2, SCRATCH);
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

    cmpleps(SRC2, SRC1);
    andps(SRC2, ONE);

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

    cmpltps(SRC1, SRC2);
    andps(SRC1, ONE);

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_FLR(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);

#if !defined(CITRA_HAS_SSE42)
    if (host_caps.has(Cpu::tSSE41)) {
#endif
        roundps(SRC1, SRC1, _MM_FROUND_FLOOR);
#if !defined(CITRA_HAS_SSE42)
    } else {
        cvttps2dq(SRC1, SRC1);
        cvtdq2ps(SRC1, SRC1);
    }
#endif

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_MAX(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);
    // SSE semantics match PICA200 ones: In case of NaN, SRC2 is returned.
    maxps(SRC1, SRC2);
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_MIN(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);
    // SSE semantics match PICA200 ones: In case of NaN, SRC2 is returned.
    minps(SRC1, SRC2);
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_MOVA(Instruction instr) {
    SwizzlePattern swiz = {(*swizzle_data)[instr.common.operand_desc_id]};

    if (!swiz.DestComponentEnabled(0) && !swiz.DestComponentEnabled(1)) {
        return; // NoOp
    }

    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);

    // Convert floats to integers using truncation (only care about X and Y components)
    cvttps2dq(SRC1, SRC1);

    // Get result
    movq(rax, SRC1);

    // Handle destination enable
    if (swiz.DestComponentEnabled(0) && swiz.DestComponentEnabled(1)) {
        // Move and sign-extend low 32 bits
        movsxd(ADDROFFS_REG_0, eax);

        // Move and sign-extend high 32 bits
        shr(rax, 32);
        movsxd(ADDROFFS_REG_1, eax);
        Compile_ClampAddressRegister(ADDROFFS_REG_0);
        Compile_ClampAddressRegister(ADDROFFS_REG_1);
    } else {
        if (swiz.DestComponentEnabled(0)) {
            // Move and sign-extend low 32 bits
            movsxd(ADDROFFS_REG_0, eax);
            Compile_ClampAddressRegister(ADDROFFS_REG_0);
        } else if (swiz.DestComponentEnabled(1)) {
            // Move and sign-extend high 32 bits
            shr(rax, 32);
            movsxd(ADDROFFS_REG_1, eax);
            Compile_ClampAddressRegister(ADDROFFS_REG_1);
        }
    }
}

void JitShader::Compile_ClampAddressRegister(Reg64 reg) {
    // An offset outside -128 to 127 reads as 0
    lea(ecx, ptr[reg + 128]);
    xor_(ebx, ebx);
    cmp(ecx, 256);
    cmovae(reg, rbx);
}

void JitShader::Compile_MOV(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_RCP(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);

    // On hardware, the result of -0 is +inf.
    xorps(SCRATCH, SCRATCH);
    addss(SRC1, SCRATCH);

    if (host_caps.has(Cpu::tAVX512F | Cpu::tAVX512VL)) {
        // Accurate to 14 bits of precisions rather than 12 bits of rcpss
        vrcp14ss(SRC1, SRC1, SRC1);
    } else {
        // TODO(bunnei): RCPSS is a pretty rough approximation, this might cause problems if Pica
        // performs this operation more accurately. This should be checked on hardware.
        rcpss(SRC1, SRC1);
    }

    shufps(SRC1, SRC1, _MM_SHUFFLE(0, 0, 0, 0)); // XYWZ -> XXXX

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_RSQ(Instruction instr) {
    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);

    // On hardware, the result of -0 is +inf.
    xorps(SCRATCH, SCRATCH);
    addss(SRC1, SCRATCH);

    if (host_caps.has(Cpu::tAVX512F | Cpu::tAVX512VL)) {
        // Accurate to 14 bits of precisions rather than 12 bits of rsqrtss
        vrsqrt14ss(SRC1, SRC1, SRC1);
    } else {
        // TODO(bunnei): RSQRTSS is a pretty rough approximation, this might cause problems if Pica
        // performs this operation more accurately. This should be checked on hardware.
        rsqrtss(SRC1, SRC1);
    }

    shufps(SRC1, SRC1, _MM_SHUFFLE(0, 0, 0, 0)); // XYWZ -> XXXX

    Compile_DestEnable(instr, SRC1);
}

void JitShader::Compile_NOP(Instruction instr) {}

void JitShader::Compile_END(Instruction instr) {
    jmp(end_handler, T_NEAR);
}

void JitShader::Compile_EndHandler() {
    L(end_handler);

    // END can be reached inside a subroutine or a nested loop, so restore the stack pointer
    mov(rsp, qword[STATE + offsetof(ShaderUnit, jit_stack_pointer)]);

    // Copy the output registers of output_mask to the next attributes of the vertex output
    Label copy_loop, copy_done;
    mov(rdx, qword[rsp + FRAME_OUTPUT]);
    test(rdx, rdx);
    jz(copy_done, T_NEAR);
    jmp(qword[rsp + FRAME_COPY]);

    // A mask without gaps (bits 0 to n-1) enters this copy at copy_dense[n]
    for (s32 reg = 15; reg >= 0; --reg) {
        L(copy_dense[reg + 1]);
        movaps(SCRATCH, xword[OUTPUT_BASE + reg * REGISTER_SIZE]);
        movaps(xword[rdx + reg * REGISTER_SIZE], SCRATCH);
    }
    L(copy_dense[0]);
    jmp(copy_done, T_NEAR);

    L(copy_sparse);
    mov(eax, dword[rsp + FRAME_OUTPUT_MASK]);
    test(eax, eax);
    jz(copy_done);
    L(copy_loop);
    bsf(ecx, eax);
    shl(ecx, 4);
    movaps(SCRATCH, xword[OUTPUT_BASE + rcx]);
    movaps(xword[rdx], SCRATCH);
    add(rdx, REGISTER_SIZE);
    lea(ecx, ptr[rax - 1]);
    and_(eax, ecx);
    jnz(copy_loop);
    L(copy_done);

    Label batch_done;
    sub(qword[rsp + FRAME_REMAINING], 1);
    jz(batch_done);
    add(INPUT_BASE, REGISTER_BANK_SIZE);
    add(qword[rsp + FRAME_OUTPUT], REGISTER_BANK_SIZE);
    jmp(qword[rsp + FRAME_ENTRY]);

    L(batch_done);

    Compile_StoreTemporaries();

    // Save conditional code
    mov(byte[STATE + offsetof(ShaderUnit, conditional_code[0])], COND0.cvt8());
    mov(byte[STATE + offsetof(ShaderUnit, conditional_code[1])], COND1.cvt8());

    // Save address/loop registers
    mov(dword[STATE + offsetof(ShaderUnit, address_registers[0])], ADDROFFS_REG_0.cvt32());
    mov(dword[STATE + offsetof(ShaderUnit, address_registers[1])], ADDROFFS_REG_1.cvt32());
    mov(dword[STATE + offsetof(ShaderUnit, address_registers[2])], LOOPCOUNT_REG);

    ABI_PopRegistersAndAdjustStack(*this, ABI_ALL_CALLEE_SAVED, 8, FRAME_SIZE);
    ret();

    align(8);
    L(copy_dense_table);
    for (const Label& entry : copy_dense) {
        putL(entry);
    }
}

void JitShader::Compile_LoadOutputBase() {
    constexpr int OutputBankShift = std::countr_zero(ShaderUnit::OutputBankSize);
    movzx(eax, byte[STATE + ShaderUnit::OutputBankOffset()]);
    shl(eax, OutputBankShift);
    lea(OUTPUT_BASE, ptr[STATE + rax + ShaderUnit::OutputOffset(0)]);
}

void JitShader::Compile_BREAK(Instruction instr) {
    Compile_Assert(loop_depth, "BREAK must be inside a LOOP");
    if (loop_depth) {
        ASSERT(!loop_break_labels.empty());
        jmp(loop_break_labels.back(), T_NEAR);
    }
}

void JitShader::Compile_BREAKC(Instruction instr) {
    Compile_Assert(loop_depth, "BREAKC must be inside a LOOP");
    if (loop_depth) {
        Compile_EvaluateCondition(instr);
        ASSERT(!loop_break_labels.empty());
        jnz(loop_break_labels.back(), T_NEAR);
    }
}

void JitShader::Compile_CALL(Instruction instr) {
    // Push offset of the return
    push(qword, (instr.flow_control.dest_offset + instr.flow_control.num_instructions));

    // Call the subroutine
    call(instruction_labels[instr.flow_control.dest_offset]);

    // Skip over the return offset that's on the stack
    add(rsp, 8);
}

void JitShader::Compile_CALLC(Instruction instr) {
    Compile_EvaluateCondition(instr);
    Label b;
    jz(b);
    Compile_CALL(instr);
    L(b);
}

void JitShader::Compile_CALLU(Instruction instr) {
    Compile_UniformCondition(instr);
    Label b;
    jz(b);
    Compile_CALL(instr);
    L(b);
}

void JitShader::Compile_CMP(Instruction instr) {
    using Op = Instruction::Common::CompareOpType::Op;
    Op op_x = instr.common.compare_op.x;
    Op op_y = instr.common.compare_op.y;

    Compile_SwizzleSrc(instr, 1, instr.common.src1, SRC1);
    Compile_SwizzleSrc(instr, 2, instr.common.src2, SRC2);

    // SSE doesn't have greater-than (GT) or greater-equal (GE) comparison operators. You need to
    // emulate them by swapping the lhs and rhs and using LT and LE. NLT and NLE can't be used here
    // because they don't match when used with NaNs.
    static const u8 cmp[] = {CMP_EQ, CMP_NEQ, CMP_LT, CMP_LE, CMP_LT, CMP_LE};

    bool invert_op_x = (op_x == Op::GreaterThan || op_x == Op::GreaterEqual);
    Xmm lhs_x = invert_op_x ? SRC2 : SRC1;
    Xmm rhs_x = invert_op_x ? SRC1 : SRC2;

    const bool known_x = op_x < std::size(cmp);
    const bool known_y = op_y < std::size(cmp);
    if (!known_x || !known_y) {
        LOG_ERROR(HW_GPU, "Unknown compare mode x={:x} y={:x}", static_cast<u32>(op_x),
                  static_cast<u32>(op_y));
    }

    if (op_x == op_y) {
        if (!known_x) {
            return;
        }

        // Compare X-component and Y-component together
        cmpps(lhs_x, rhs_x, cmp[op_x]);
        movq(COND0, lhs_x);

        mov(COND1, COND0);
        shr(COND0.cvt32(), 31); // ignores upper 32 bits in source
        shr(COND1, 63);
    } else {
        bool invert_op_y = (op_y == Op::GreaterThan || op_y == Op::GreaterEqual);
        Xmm lhs_y = invert_op_y ? SRC2 : SRC1;
        Xmm rhs_y = invert_op_y ? SRC1 : SRC2;

        // Compare X-component
        if (known_x) {
            movaps(SCRATCH, lhs_x);
            cmpss(SCRATCH, rhs_x, cmp[op_x]);
            movq(COND0, SCRATCH);
            shr(COND0.cvt32(), 31); // ignores upper 32 bits in source
        }

        // Compare Y-component
        if (known_y) {
            cmpps(lhs_y, rhs_y, cmp[op_y]);
            movq(COND1, lhs_y);
            shr(COND1, 63);
        }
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

    Compile_SanitizedMul(SRC1, SRC2, SCRATCH);
    addps(SRC1, SRC3);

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
    jz(l_else, T_NEAR);

    // Compile the code that corresponds to the condition evaluating as true
    Compile_Block(instr.flow_control.dest_offset);

    // If there isn't an "ELSE" condition, we are done here
    if (instr.flow_control.num_instructions == 0) {
        L(l_else);
        return;
    }

    jmp(l_endif, T_NEAR);

    L(l_else);
    // This code corresponds to the "ELSE" condition
    // Comple the code that corresponds to the condition evaluating as false
    Compile_Block(instr.flow_control.dest_offset + instr.flow_control.num_instructions);

    L(l_endif);
}

void JitShader::Compile_LOOP(Instruction instr) {
    Compile_Assert(instr.flow_control.dest_offset >= program_counter,
                   "Backwards loops not supported");
    Compile_Assert(loop_depth < 1, "Nested loops may not be supported");
    if (loop_depth++) {
        const auto loop_save_regs = BuildRegSet({LOOPCOUNT_REG, LOOPINC, LOOPCOUNT});
        ABI_PushRegistersAndAdjustStack(*this, loop_save_regs, 0);
    }

    // This decodes the fields from the integer uniform at index instr.flow_control.int_uniform_id.
    // The Y (LOOPCOUNT_REG) and Z (LOOPINC) component are kept multiplied by 16 (Left shifted by
    // 4 bits) to be used as an offset into the 16-byte vector registers later
    std::size_t offset = Uniforms::GetIntUniformOffset(instr.flow_control.int_uniform_id);
    mov(LOOPCOUNT, dword[UNIFORMS + offset]);
    mov(LOOPCOUNT_REG, LOOPCOUNT);
    shr(LOOPCOUNT_REG, 8);
    and_(LOOPCOUNT_REG, 0xFF); // Y-component is the start
    mov(LOOPINC, LOOPCOUNT);
    shr(LOOPINC, 16);
    and_(LOOPINC, 0xFF);                // Z-component is the incrementer
    movzx(LOOPCOUNT, LOOPCOUNT.cvt8()); // X-component is iteration count
    add(LOOPCOUNT, 1);                  // Iteration count is X-component + 1

    Label l_loop_start;
    L(l_loop_start);

    loop_break_labels.emplace_back(Xbyak::Label());
    Compile_Block(instr.flow_control.dest_offset + 1);

    add(LOOPCOUNT_REG, LOOPINC); // Increment LOOPCOUNT_REG by Z-component
    sub(LOOPCOUNT, 1);           // Increment loop count by 1
    jnz(l_loop_start);           // Loop if not equal

    L(loop_break_labels.back());
    loop_break_labels.pop_back();

    if (--loop_depth) {
        const auto loop_save_regs = BuildRegSet({LOOPCOUNT_REG, LOOPINC, LOOPCOUNT});
        ABI_PopRegistersAndAdjustStack(*this, loop_save_regs, 0);
    }
}

void JitShader::Compile_JMP(Instruction instr) {
    if (instr.opcode.Value() == OpCode::Id::JMPC)
        Compile_EvaluateCondition(instr);
    else if (instr.opcode.Value() == OpCode::Id::JMPU)
        Compile_UniformCondition(instr);
    else
        UNREACHABLE();

    bool inverted_condition =
        (instr.opcode.Value() == OpCode::Id::JMPU) && (instr.flow_control.num_instructions & 1);

    Label& b = instruction_labels[instr.flow_control.dest_offset];
    if (inverted_condition) {
        jz(b, T_NEAR);
    } else {
        jnz(b, T_NEAR);
    }
}

static void Emit(GeometryEmitter* emitter, ShaderUnit* unit) {
    emitter->Emit(unit->output[unit->output_bank]);
    unit->output_bank = !unit->output_bank;
}

void JitShader::Compile_EMIT(Instruction instr) {
    Label have_emitter, end;
    mov(rax, qword[STATE + offsetof(ShaderUnit, emitter_ptr)]);
    test(rax, rax);
    jnz(have_emitter, T_NEAR);

    ABI_PushRegistersAndAdjustStack(*this, PersistentCallerSavedRegs(), 0);
    mov(ABI_PARAM1, reinterpret_cast<std::size_t>("Execute EMIT on VS"));
    CallFarFunction(*this, LogCritical);
    ABI_PopRegistersAndAdjustStack(*this, PersistentCallerSavedRegs(), 0);
    jmp(end, T_NEAR);

    L(have_emitter);
    ABI_PushRegistersAndAdjustStack(*this, PersistentCallerSavedRegs(), 0);
    mov(ABI_PARAM1, rax);
    mov(ABI_PARAM2, STATE);
    CallFarFunction(*this, Emit);
    ABI_PopRegistersAndAdjustStack(*this, PersistentCallerSavedRegs(), 0);
    Compile_LoadOutputBase();
    L(end);
}

void JitShader::Compile_SETE(Instruction instr) {
    Label have_emitter, end;
    mov(rax, qword[STATE + offsetof(ShaderUnit, emitter_ptr)]);
    test(rax, rax);
    jnz(have_emitter, T_NEAR);

    ABI_PushRegistersAndAdjustStack(*this, PersistentCallerSavedRegs(), 0);
    mov(ABI_PARAM1, reinterpret_cast<std::size_t>("Execute SETEMIT on VS"));
    CallFarFunction(*this, LogCritical);
    ABI_PopRegistersAndAdjustStack(*this, PersistentCallerSavedRegs(), 0);
    jmp(end, T_NEAR);

    L(have_emitter);
    const GeometryEmitter::EmitState new_state{
        .winding = instr.setemit.winding != 0,
        .prim_emit = instr.setemit.prim_emit != 0,
        .vertex_id = static_cast<uint8_t>(instr.setemit.vertex_id),
    };
    mov(byte[rax + offsetof(GeometryEmitter, emit_state)], new_state.raw);
    L(end);
}

std::optional<Xmm> JitShader::TemporaryReg(u32 index) const {
    const s8 reg = temporary_regs[index];
    if (reg < 0) {
        return std::nullopt;
    }
    return TEMPORARY_REGS[reg];
}

void JitShader::AllocateTemporaries() {
    std::array<u32, 16> uses{};
    const auto count = [&uses](auto field) {
        const auto reg = field.Value();
        if (reg.GetRegisterType() == RegisterType::Temporary) {
            ++uses[reg.GetIndex()];
        }
    };
    for (const u32 raw : *program_code) {
        const Instruction instr{raw};
        const auto info = instr.opcode.Value().GetInfo();
        if (info.type == OpCode::Type::Arithmetic) {
            const bool inverted = (info.subtype & OpCode::Info::SrcInversed) != 0;
            count(instr.common.dest);
            inverted ? count(instr.common.src1i) : count(instr.common.src1);
            inverted ? count(instr.common.src2i) : count(instr.common.src2);
        } else if (info.type == OpCode::Type::MultiplyAdd) {
            const bool inverted = instr.opcode.Value().EffectiveOpCode() == OpCode::Id::MADI;
            count(instr.mad.dest);
            count(instr.mad.src1);
            inverted ? count(instr.mad.src2i) : count(instr.mad.src2);
            inverted ? count(instr.mad.src3i) : count(instr.mad.src3);
        }
    }

    std::array<u32, 16> order;
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(),
                     [&uses](u32 a, u32 b) { return uses[a] > uses[b]; });
    temporary_regs.fill(-1);
    allocated_temporaries.clear();
    for (std::size_t i = 0; i < TEMPORARY_REGS.size() && uses[order[i]] != 0; ++i) {
        temporary_regs[order[i]] = static_cast<s8>(i);
        allocated_temporaries.push_back(order[i]);
    }
}

void JitShader::Compile_LoadTemporaries() {
    for (const u32 index : allocated_temporaries) {
        movaps(*TemporaryReg(index), xword[STATE + ShaderUnit::TemporaryOffset(index)]);
    }
}

void JitShader::Compile_StoreTemporaries() {
    for (const u32 index : allocated_temporaries) {
        movaps(xword[STATE + ShaderUnit::TemporaryOffset(index)], *TemporaryReg(index));
    }
}

void JitShader::Compile_Block(u32 end) {
    while (program_counter < end) {
        Compile_NextInstr();
    }
}

void JitShader::Compile_Return() {
    // Peek return offset on the stack and check if we're at that offset
    mov(rax, qword[rsp + 8]);
    cmp(eax, (program_counter));

    // If so, jump back to before CALL
    Label b;
    jnz(b);
    ret();
    L(b);
}

void JitShader::Compile_NextInstr() {
    if (std::binary_search(return_offsets.begin(), return_offsets.end(), program_counter)) {
        Compile_Return();
    }

    L(instruction_labels[program_counter]);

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

    OpCode::Id opcode = instr.opcode.Value();
    auto instr_func = instr_table[static_cast<u32>(opcode)];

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
    program = (CompiledShader*)getCurr();
    program_counter = 0;
    loop_depth = 0;
    instruction_labels.fill(Xbyak::Label());

    // Find all `CALL` instructions and identify return locations
    FindReturnOffsets();
    AllocateTemporaries();

    // The stack pointer is 8 modulo 16 at the entry of a procedure
    // The return offset slot gets a dummy value, to catch any potential return checks
    // (see Compile_Return) that happen in shader main routine.
    ABI_PushRegistersAndAdjustStack(*this, ABI_ALL_CALLEE_SAVED, 8, FRAME_SIZE);
    mov(qword[rsp + FRAME_RETURN_OFFSET], -1);

    mov(rax, ABI_PARAM3);
    mov(UNIFORMS, ABI_PARAM1);
    mov(STATE, ABI_PARAM2);
    mov(rcx, qword[rax + offsetof(Batch, entry)]);
    mov(qword[rsp + FRAME_ENTRY], rcx);
    mov(rcx, qword[rax + offsetof(Batch, count)]);
    mov(qword[rsp + FRAME_REMAINING], rcx);
    mov(rcx, qword[rax + offsetof(Batch, output)]);
    mov(qword[rsp + FRAME_OUTPUT], rcx);
    mov(ecx, dword[rax + offsetof(Batch, output_mask)]);
    mov(dword[rsp + FRAME_OUTPUT_MASK], ecx);
    {
        // A mask without gaps plus one is a power of two, 1 << n
        Label sparse, store_copy;
        lea(edx, ptr[rcx + 1]);
        test(ecx, edx);
        jnz(sparse);
        bsf(edx, edx);
        lea(rcx, ptr[rip + copy_dense_table]);
        mov(rcx, qword[rcx + rdx * 8]);
        jmp(store_copy);
        L(sparse);
        lea(rcx, ptr[rip + copy_sparse]);
        L(store_copy);
        mov(qword[rsp + FRAME_COPY], rcx);
    }
    mov(INPUT_BASE, qword[rax + offsetof(Batch, input)]);
    mov(qword[STATE + offsetof(ShaderUnit, jit_stack_pointer)], rsp);
    Compile_LoadOutputBase();
    Compile_LoadTemporaries();

    // Load address/loop registers
    movsxd(ADDROFFS_REG_0, dword[STATE + offsetof(ShaderUnit, address_registers[0])]);
    movsxd(ADDROFFS_REG_1, dword[STATE + offsetof(ShaderUnit, address_registers[1])]);
    mov(LOOPCOUNT_REG, dword[STATE + offsetof(ShaderUnit, address_registers[2])]);
    Compile_ClampAddressRegister(ADDROFFS_REG_0);
    Compile_ClampAddressRegister(ADDROFFS_REG_1);

    // Load conditional code
    movzx(COND0, byte[STATE + offsetof(ShaderUnit, conditional_code[0])]);
    movzx(COND1, byte[STATE + offsetof(ShaderUnit, conditional_code[1])]);

    // Used to set a register to one
    static const __m128 one = {1.f, 1.f, 1.f, 1.f};
    mov(rax, reinterpret_cast<std::size_t>(&one));
    movaps(ONE, xword[rax]);

    // Used to negate registers
    static const __m128 neg = {-0.f, -0.f, -0.f, -0.f};
    mov(rax, reinterpret_cast<std::size_t>(&neg));
    movaps(NEGBIT, xword[rax]);

    // Jump to start of the shader program
    jmp(qword[rsp + FRAME_ENTRY]);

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

    // Free memory that's no longer needed
    program_code = nullptr;
    swizzle_data = nullptr;
    return_offsets.clear();
    return_offsets.shrink_to_fit();

    ready();

    ASSERT_MSG(getSize() <= MAX_SHADER_SIZE, "Compiled a shader that exceeds the allocated size!");
    LOG_DEBUG(HW_GPU, "Compiled shader size={}", getSize());
}

JitShader::JitShader() : Xbyak::CodeGenerator(MAX_SHADER_SIZE) {}

void JitShader::Run(const ShaderSetup& setup, ShaderUnit& state, u32 offset) const {
    const Batch batch{
        .entry = instruction_labels[offset].getAddress(),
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
        .entry = instruction_labels[offset].getAddress(),
        .input = inputs,
        .output = outputs,
        .count = count,
        .output_mask = output_mask,
    };
    program(&setup.uniforms, &state, &batch);
}

void JitShader::Compile_Log2(Xbyak::Label subroutine) {
    // SSE does not have a log instruction, thus we must approximate.
    // We perform this approximation first performaing a range reduction into the range [1.0, 2.0).
    // A minimax polynomial which was fit for the function log2(x) / (x - 1) is then evaluated.
    // We multiply the result by (x - 1) then restore the result into the appropriate range.

    // Coefficients for the minimax polynomial.
    // f(x) computes approximately log2(x) / (x - 1).
    // f(x) = c4 + x * (c3 + x * (c2 + x * (c1 + x * c0)).
    align(64);
    const void* c0 = getCurr();
    dd(0x3d74552f);
    const void* c1 = getCurr();
    dd(0xbeee7397);
    const void* c2 = getCurr();
    dd(0x3fbd96dd);
    const void* c3 = getCurr();
    dd(0xc02153f6);
    const void* c4 = getCurr();
    dd(0x4038d96c);

    align(16);
    const void* negative_infinity_vector = getCurr();
    dd(0xff800000);
    dd(0xff800000);
    dd(0xff800000);
    dd(0xff800000);
    const void* default_qnan_vector = getCurr();
    dd(0x7fc00000);
    dd(0x7fc00000);
    dd(0x7fc00000);
    dd(0x7fc00000);

    Xbyak::Label input_is_nan, input_is_zero, input_out_of_range;

    align(16);
    L(input_out_of_range);
    je(input_is_zero);
    movaps(SRC1, xword[rip + default_qnan_vector]);
    ret();
    L(input_is_zero);
    movaps(SRC1, xword[rip + negative_infinity_vector]);
    ret();

    align(16);
    L(subroutine);

    // Here we handle edge cases: input in {NaN, 0, -Inf, Negative}.
    xorps(SCRATCH, SCRATCH);
    ucomiss(SCRATCH, SRC1);
    jp(input_is_nan);
    jae(input_out_of_range);

    // Split input: SRC1=MANT[1,2) SCRATCH2=Exponent
    if (host_caps.has(Cpu::tAVX512F | Cpu::tAVX512VL)) {
        vgetexpss(SCRATCH2, SRC1, SRC1);
        vgetmantss(SRC1, SRC1, SRC1, 0x0'0);
    } else {
        movd(eax, SRC1);
        mov(edx, eax);
        and_(eax, 0x7f800000);
        and_(edx, 0x007fffff);
        or_(edx, 0x3f800000);
        movd(SRC1, edx);
        // SRC1 now contains the mantissa of the input.
        shr(eax, 23);
        sub(eax, 0x7f);
        cvtsi2ss(SCRATCH2, eax);
        // SCRATCH2 now contains the exponent of the input.
    }

    movss(SCRATCH, xword[rip + c0]);

    // Complete computation of polynomial
    if (host_caps.has(Cpu::tFMA)) {
        vfmadd213ss(SCRATCH, SRC1, xword[rip + c1]);
        vfmadd213ss(SCRATCH, SRC1, xword[rip + c2]);
        vfmadd213ss(SCRATCH, SRC1, xword[rip + c3]);
        vfmadd213ss(SCRATCH, SRC1, xword[rip + c4]);
        subss(SRC1, ONE);
        vfmadd231ss(SCRATCH2, SCRATCH, SRC1);
    } else {
        mulss(SCRATCH, SRC1);
        addss(SCRATCH, xword[rip + c1]);
        mulss(SCRATCH, SRC1);
        addss(SCRATCH, xword[rip + c2]);
        mulss(SCRATCH, SRC1);
        addss(SCRATCH, xword[rip + c3]);
        mulss(SCRATCH, SRC1);
        subss(SRC1, ONE);
        addss(SCRATCH, xword[rip + c4]);
        mulss(SCRATCH, SRC1);
        addss(SCRATCH2, SCRATCH);
    }

    // Duplicate result across vector
    xorps(SRC1, SRC1); // break dependency chain
    movss(SRC1, SCRATCH2);
    L(input_is_nan);
    shufps(SRC1, SRC1, _MM_SHUFFLE(0, 0, 0, 0));

    ret();
}

void JitShader::Compile_Exp2(Xbyak::Label subroutine) {

    // SSE does not have a exp instruction, thus we must approximate.
    // We perform this approximation first performaing a range reduction into the range [-0.5, 0.5).
    // A minimax polynomial which was fit for the function exp2(x) is then evaluated.
    // We then restore the result into the appropriate range.

    align(64);
    const void* input_max = getCurr();
    dd(0x43010000);
    const void* input_min = getCurr();
    dd(0xc2fdffff);
    const void* c0 = getCurr();
    dd(0x3c5dbe69);
    const void* half = getCurr();
    dd(0x3f000000);
    const void* c1 = getCurr();
    dd(0x3d5509f9);
    const void* c2 = getCurr();
    dd(0x3e773cc5);
    const void* c3 = getCurr();
    dd(0x3f3168b3);
    const void* c4 = getCurr();
    dd(0x3f800016);

    Xbyak::Label ret_label;

    align(16);
    L(subroutine);

    // Handle edge cases
    ucomiss(SRC1, SRC1);
    jp(ret_label);

    // Decompose input:
    // SCRATCH=2^round(input)
    // SRC1=input-round(input) [-0.5, 0.5)
    if (host_caps.has(Cpu::tAVX512F | Cpu::tAVX512VL)) {
        // input - 0.5
        vsubss(SCRATCH, SRC1, xword[rip + half]);

        // trunc(input - 0.5)
        vrndscaless(SCRATCH2, SCRATCH, SCRATCH, _MM_FROUND_TRUNC);

        // SCRATCH = 1 * 2^(trunc(input - 0.5))
        vscalefss(SCRATCH, ONE, SCRATCH2);

        // SRC1 = input-trunc(input - 0.5)
        vsubss(SRC1, SRC1, SCRATCH2);
    } else {
        // Clamp to maximum range since we shift the value directly into the exponent.
        minss(SRC1, xword[rip + input_max]);
        maxss(SRC1, xword[rip + input_min]);

        if (host_caps.has(Cpu::tAVX)) {
            vsubss(SCRATCH, SRC1, xword[rip + half]);
        } else {
            movss(SCRATCH, SRC1);
            subss(SCRATCH, xword[rip + half]);
        }

#if !defined(CITRA_HAS_SSE42)
        if (host_caps.has(Cpu::tSSE41)) {
#endif
            roundss(SCRATCH, SCRATCH, _MM_FROUND_TRUNC);
            cvtss2si(eax, SCRATCH);
#if !defined(CITRA_HAS_SSE42)
        } else {
            cvtss2si(eax, SCRATCH);
            cvtsi2ss(SCRATCH, eax);
        }
#endif
        // SCRATCH now contains input rounded to the nearest integer.
        add(eax, 0x7f);
        subss(SRC1, SCRATCH);
        // SRC1 contains input - round(input), which is in [-0.5, 0.5).
        shl(eax, 23);
        movd(SCRATCH, eax);
        // SCRATCH contains 2^(round(input)).
    }

    // Complete computation of polynomial.
    movss(SCRATCH2, xword[rip + c0]);

    if (host_caps.has(Cpu::tFMA)) {
        vfmadd213ss(SCRATCH2, SRC1, xword[rip + c1]);
        vfmadd213ss(SCRATCH2, SRC1, xword[rip + c2]);
        vfmadd213ss(SCRATCH2, SRC1, xword[rip + c3]);
        vfmadd213ss(SRC1, SCRATCH2, xword[rip + c4]);
    } else {
        mulss(SCRATCH2, SRC1);
        addss(SCRATCH2, xword[rip + c1]);
        mulss(SCRATCH2, SRC1);
        addss(SCRATCH2, xword[rip + c2]);
        mulss(SCRATCH2, SRC1);
        addss(SCRATCH2, xword[rip + c3]);
        mulss(SRC1, SCRATCH2);
        addss(SRC1, xword[rip + c4]);
    }

    mulss(SRC1, SCRATCH);

    // Duplicate result across vector
    L(ret_label);
    shufps(SRC1, SRC1, _MM_SHUFFLE(0, 0, 0, 0));

    ret();
}

} // namespace Pica::Shader

#endif // CITRA_ARCH(x86_64)
