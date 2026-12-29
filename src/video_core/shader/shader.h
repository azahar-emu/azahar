// Copyright 2015-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <memory>
#include "common/common_types.h"
#include "video_core/pica/output_vertex.h"

namespace Pica {

struct ShaderSetup;
struct ShaderUnit;

/// Abs limit of the y component of LIT.
constexpr float LIT_Y_LIMIT = 127.99609375f;

class ShaderEngine {
public:
    virtual ~ShaderEngine() = default;

    /**
     * Performs any shader unit setup that only needs to happen once per shader (as opposed to once
     * per vertex, which would happen within the `Run` function).
     */
    virtual void SetupBatch(ShaderSetup& setup, u32 entry_point) = 0;

    /**
     * Runs the currently setup shader.
     *
     * @param setup Shader engine state, must be setup with SetupBatch on each shader change.
     * @param state Shader unit state, must be setup with input data before each shader invocation.
     */
    virtual void Run(const ShaderSetup& setup, ShaderUnit& state) const = 0;

    /**
     * Runs the currently setup shader once per vertex. The state carries over from one vertex to
     * the next as with consecutive Run calls.
     */
    virtual void RunBatch(const ShaderSetup& setup, ShaderUnit& state,
                          const AttributeBuffer* inputs, AttributeBuffer* outputs, u32 output_mask,
                          u32 count) const;
};

std::unique_ptr<ShaderEngine> CreateEngine(bool use_jit);

} // namespace Pica
