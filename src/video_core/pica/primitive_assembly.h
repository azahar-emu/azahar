// Copyright 2014-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <boost/serialization/access.hpp>
#include <boost/serialization/array.hpp>
#include "common/logging/log.h"
#include "video_core/pica/output_vertex.h"
#include "video_core/pica/regs_pipeline.h"

namespace Pica {

/**
 * Utility class to build triangles from a series of vertices,
 * according to a given triangle topology.
 */
struct PrimitiveAssembler {
    explicit PrimitiveAssembler(
        PipelineRegs::TriangleTopology topology = PipelineRegs::TriangleTopology::List);

    /**
     * Queues a vertex, builds primitives from the vertex queue according to the given
     * triangle topology, and calls triangle_handler for each generated primitive.
     * NOTE: We could specify the triangle handler in the constructor, but this way we can
     * keep event and handler code next to each other.
     */
    template <typename TriangleHandler>
    void SubmitVertex(const OutputVertex& vtx, TriangleHandler&& triangle_handler) {
        switch (topology) {
        case PipelineRegs::TriangleTopology::List:
        case PipelineRegs::TriangleTopology::Shader:
            if (buffer_index < 2) {
                buffer[buffer_index++] = vtx;
            } else {
                buffer_index = 0;
                if (topology == PipelineRegs::TriangleTopology::Shader && winding) {
                    triangle_handler(buffer[1], buffer[0], vtx);
                    winding = false;
                } else {
                    triangle_handler(buffer[0], buffer[1], vtx);
                }
            }
            break;

        case PipelineRegs::TriangleTopology::Strip:
        case PipelineRegs::TriangleTopology::Fan:
            if (strip_ready) {
                triangle_handler(buffer[0], buffer[1], vtx);
            }

            buffer[buffer_index] = vtx;
            strip_ready |= (buffer_index == 1);

            if (topology == PipelineRegs::TriangleTopology::Strip) {
                buffer_index = !buffer_index;
            } else if (topology == PipelineRegs::TriangleTopology::Fan) {
                buffer_index = 1;
            }
            break;

        default:
            LOG_ERROR(HW_GPU, "Unknown triangle topology {:x}:", (int)topology);
            break;
        }
    }

    /**
     * Invert the vertex order of the next triangle. Called by geometry shader emitter.
     * This only takes effect for TriangleTopology::Shader.
     */
    void SetWinding() noexcept {
        winding = true;
    }

    /**
     * Resets the internal state of the PrimitiveAssembler.
     */
    void Reset() {
        buffer_index = 0;
        strip_ready = false;
        winding = false;
    }

    /**
     * Reconfigures the PrimitiveAssembler to use a different triangle topology.
     */
    void Reconfigure(PipelineRegs::TriangleTopology topology) {
        Reset();
        this->topology = topology;
    }

    /**
     * Returns whether the PrimitiveAssembler has an empty internal buffer.
     */
    bool IsEmpty() const {
        return buffer_index == 0 && !strip_ready;
    }

    /**
     * Returns the current topology.
     */
    PipelineRegs::TriangleTopology GetTopology() const {
        return topology;
    }

private:
    PipelineRegs::TriangleTopology topology;
    int buffer_index = 0;
    std::array<OutputVertex, 2> buffer;
    bool strip_ready = false;
    bool winding = false;

    template <class Archive>
    void serialize(Archive& ar, const unsigned int version) {
        ar & topology;
        ar & buffer_index;
        ar & buffer;
        ar & strip_ready;
        ar & winding;
    }
    friend class boost::serialization::access;
};

} // namespace Pica
