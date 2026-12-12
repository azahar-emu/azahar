// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <boost/container/static_vector.hpp>
#include "common/assert.h"
#include "common/bit_field.h"
#include "common/common_funcs.h"
#include "common/math_util.h"
#include "common/vector_math.h"
#include "video_core/pica_types.h"

namespace Pica {

struct RasterizerRegs {
    enum class CullMode : u32 {
        // Select which polygons are considered to be "frontfacing".
        KeepAll = 0,
        KeepClockWise = 1,
        KeepCounterClockWise = 2,
        KeepAll2 = 3,
    };

    union {
        BitField<0, 2, CullMode> cull_mode;
    };

    BitField<0, 24, u32> viewport_size_x;

    BitField<1, 31, u32> viewport_size_x_inv;

    BitField<0, 24, u32> viewport_size_y;

    BitField<1, 31, u32> viewport_size_y_inv;

    INSERT_PADDING_WORDS(0x2);

    BitField<0, 1, u32> clip_enable;
    BitField<0, 24, u32> clip_coef[4]; // float24

    Common::Vec4<f24> GetClipCoef() const {
        return {f24::FromRaw(clip_coef[0]), f24::FromRaw(clip_coef[1]), f24::FromRaw(clip_coef[2]),
                f24::FromRaw(clip_coef[3])};
    }

    /// Window positions have ten bits per axis. A fragment lands at the corner plus its position in
    /// the viewport, modulo WindowFragmentWrap, so a window corner close to 1024 will cause
    /// fragments to wrap around.
    static constexpr s32 WindowFragmentWrap = 1024;

    /// Vertex positions in the viewport saturate here (12.4 fixed point), so nothing past it is
    /// drawn
    static constexpr s32 MaxViewportPosition = 4096;

    /// Holds a copy of the viewport, but starting at corner - n * WindowFragmentWrap (for the X and
    /// Y axis), with n depending on the viewport size. This is needed to emulate the wrap behaviour
    /// on the host GPU, by drawing the viewport multiple times at growing negative offsets.
    struct ViewportWrapData {
        /// The whole viewport, but transformed by corner - n * WindowFragmentWrap.
        Common::Rectangle<s32> viewport;
        /// The part of the viewport with positions below MaxViewportPosition, the only part the
        /// rasterizer can draw.
        Common::Rectangle<s32> reachable;
    };

    /// Calculates the list of ViewportWrapData from the registers for Host GPU usage.
    /// On each axis the viewport is placed at corner - n * WindowFragmentWrap for every n that
    /// leaves part of its reachable positions between 0 and WindowFragmentWrap - 1, and that part
    /// is what lands in the window. That is at most four places for a viewport up to
    /// WindowFragmentWrap on each side, plus the remainder, so 5*5=25 copies.
    boost::container::static_vector<ViewportWrapData, 25> CalculateViewportWraps() const {
        // These registers hold half-width and half-height, so must be multiplied by 2. The size is
        // kept within what the rectangles below can hold.
        const auto size = [](u32 half_size) {
            constexpr f32 limit = static_cast<f32>(std::numeric_limits<s32>::max() / 2);
            const f32 value = f24::FromRaw(half_size).ToFloat32() * 2;
            return static_cast<s32>(std::isnan(value) ? 0.0f : std::clamp(value, -limit, limit));
        };
        const s32 width = size(viewport_size_x);
        const s32 height = size(viewport_size_y);

        // Nearly every viewport ends inside the window on both axes, early exit.
        const s32 left = viewport_corner.x;
        const s32 bottom = viewport_corner.y;
        const s32 right = left + width;
        const s32 top = bottom + height;
        boost::container::static_vector<ViewportWrapData, 25> wraps;
        if (right > 0 && right <= WindowFragmentWrap && top > 0 && top <= WindowFragmentWrap) {
            const Common::Rectangle<s32> rect{left, top, right, bottom};
            wraps.push_back({rect, rect});
            return wraps;
        }

        const s32 reachable_width = std::min(width, MaxViewportPosition);
        const s32 reachable_height = std::min(height, MaxViewportPosition);

        const auto offsets = [](s32 corner, s32 reachable) {
            boost::container::static_vector<s32, 5> out;
            for (s32 period = 0; period < corner + reachable; period += WindowFragmentWrap) {
                out.push_back(corner - period);
            }
            return out;
        };

        const auto xs = offsets(left, reachable_width);
        for (const s32 y : offsets(bottom, reachable_height)) {
            for (const s32 x : xs) {
                // left, top, right, bottom
                wraps.push_back({{x, y + height, x + width, y},
                                 {x, y + reachable_height, x + reachable_width, y}});
            }
        }
        return wraps;
    }

    INSERT_PADDING_WORDS(0x1);

    BitField<0, 24, u32> viewport_depth_range;      // float24
    BitField<0, 24, u32> viewport_depth_near_plane; // float24

    BitField<0, 3, u32> vs_output_total;

    union VSOutputAttributes {
        // Maps components of output vertex attributes to semantics
        enum Semantic : u32 {
            POSITION_X = 0,
            POSITION_Y = 1,
            POSITION_Z = 2,
            POSITION_W = 3,

            QUATERNION_X = 4,
            QUATERNION_Y = 5,
            QUATERNION_Z = 6,
            QUATERNION_W = 7,

            COLOR_R = 8,
            COLOR_G = 9,
            COLOR_B = 10,
            COLOR_A = 11,

            TEXCOORD0_U = 12,
            TEXCOORD0_V = 13,
            TEXCOORD1_U = 14,
            TEXCOORD1_V = 15,

            TEXCOORD0_W = 16,

            VIEW_X = 18,
            VIEW_Y = 19,
            VIEW_Z = 20,

            TEXCOORD2_U = 22,
            TEXCOORD2_V = 23,

            INVALID = 31,
        };

        BitField<0, 5, Semantic> map_x;
        BitField<8, 5, Semantic> map_y;
        BitField<16, 5, Semantic> map_z;
        BitField<24, 5, Semantic> map_w;

        u32 raw;
    } vs_output_attributes[7];

    void ValidateSemantics() {
        for (std::size_t attrib = 0; attrib < vs_output_total; ++attrib) {
            const u32 output_register_map = vs_output_attributes[attrib].raw;
            for (std::size_t comp = 0; comp < 4; ++comp) {
                const u32 semantic = (output_register_map >> (8 * comp)) & 0x1F;
                ASSERT_MSG(semantic < 24 || semantic == VSOutputAttributes::INVALID,
                           "Invalid/unknown semantic id: {}", semantic);
            }
        }
    }

    INSERT_PADDING_WORDS(0xe);

    enum class ScissorMode : u32 {
        Disabled = 0,
        Exclude = 1, // Exclude pixels inside the scissor box

        Include = 3 // Exclude pixels outside the scissor box
    };

    struct {
        BitField<0, 2, ScissorMode> mode;

        union {
            BitField<0, 10, u32> x1;
            BitField<16, 10, u32> y1;
        };

        union {
            BitField<0, 10, u32> x2;
            BitField<16, 10, u32> y2;
        };
    } scissor_test;

    union {
        BitField<0, 10, u32> x;
        BitField<16, 10, u32> y;
    } viewport_corner;

    INSERT_PADDING_WORDS(0x1);

    // TODO: early depth
    INSERT_PADDING_WORDS(0x1);

    INSERT_PADDING_WORDS(0x2);

    enum DepthBuffering : u32 {
        WBuffering = 0,
        ZBuffering = 1,
    };
    BitField<0, 1, DepthBuffering> depthmap_enable;

    INSERT_PADDING_WORDS(0x12);
};

static_assert(sizeof(RasterizerRegs) == 0x40 * sizeof(u32),
              "RasterizerRegs struct has incorrect size");

} // namespace Pica
