// Copyright 2015-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "common/arch.h"
#include "common/bit_set.h"
#include "video_core/pica/shader_unit.h"
#include "video_core/shader/shader_interpreter.h"
#if CITRA_ARCH(x86_64) || CITRA_ARCH(arm64)
#include "video_core/shader/shader_jit.h"
#endif
#include "video_core/shader/shader.h"

namespace Pica {

void ShaderEngine::RunBatch(const ShaderSetup& setup, ShaderUnit& state,
                            const AttributeBuffer* inputs, AttributeBuffer* outputs,
                            u32 output_mask, u32 count) const {
    for (u32 i = 0; i < count; ++i) {
        state.input = inputs[i];
        Run(setup, state);
        u32 index = 0;
        for (u32 reg : Common::BitSet<u32>(output_mask)) {
            outputs[i][index++] = state.output[state.output_bank][reg];
        }
    }
}

std::unique_ptr<ShaderEngine> CreateEngine(bool use_jit) {
#if CITRA_ARCH(x86_64) || CITRA_ARCH(arm64)
    if (use_jit) {
        return std::make_unique<Shader::JitEngine>();
    }
#endif

    return std::make_unique<Shader::InterpreterEngine>();
}

} // namespace Pica
