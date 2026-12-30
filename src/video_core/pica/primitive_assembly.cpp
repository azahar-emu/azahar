// Copyright 2014-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "video_core/pica/primitive_assembly.h"

namespace Pica {

PrimitiveAssembler::PrimitiveAssembler(PipelineRegs::TriangleTopology topology)
    : topology(topology) {}

} // namespace Pica
