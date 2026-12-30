// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <span>
#include <boost/container/static_vector.hpp>
#include "common/hash.h"
#include "common/math_util.h"
#include "video_core/pica/regs_rasterizer.h"
#include "video_core/rasterizer_cache/slot_id.h"
#include "video_core/rasterizer_cache/surface_params.h"

namespace VideoCore {

class SurfaceBase;

struct ViewportInfo {
    s32 x;
    s32 y;
    s32 width;
    s32 height;
};

/// Where the viewport lands on the framebuffer, and the part of the framebuffer it covers
struct ViewportPlacement {
    ViewportInfo viewport;
    Common::Rectangle<u32> draw_rect;
};

struct FramebufferParams {
    SurfaceId color_id;
    SurfaceId depth_id;
    u32 color_level;
    u32 depth_level;
    /// The color surface is written as a storage image, nothing is attached
    bool color_storage;
    INSERT_PADDING_BYTES(3);

    bool operator==(const FramebufferParams& params) const noexcept {
        return std::memcmp(this, &params, sizeof(FramebufferParams)) == 0;
    }

    u64 Hash() const noexcept {
        return Common::ComputeHash64(this, sizeof(FramebufferParams));
    }

    u32 Index(VideoCore::SurfaceType type) const noexcept {
        switch (type) {
        case VideoCore::SurfaceType::Color:
            return 0;
        case VideoCore::SurfaceType::Depth:
        case VideoCore::SurfaceType::DepthStencil:
            return 1;
        default:
            LOG_CRITICAL(HW_GPU, "Unknown surface type in framebuffer");
            return 0;
        }
    }
};
static_assert(std::has_unique_object_representations_v<FramebufferParams>,
              "FramebufferParams is not suitable for hashing");

template <class T>
class RasterizerCache;

/**
 * @brief FramebufferHelper is a RAII wrapper over backend specific framebuffer handle that
 * provides the viewport/scissor/draw rectanges and performs automatic rasterizer cache invalidation
 * when out of scope.
 */
template <class T>
class FramebufferHelper {
public:
    explicit FramebufferHelper(
        RasterizerCache<T>* res_cache_, typename T::Framebuffer* fb_, bool flip_rect,
        const Pica::RasterizerRegs& regs,
        std::span<const Pica::RasterizerRegs::ViewportWrapData> viewport_wraps,
        Common::Rectangle<u32> surfaces_rect)
        : res_cache{res_cache_}, fb{fb_} {
        const u32 res_scale = fb->Scale();
        const u32 height = surfaces_rect.GetHeight() / res_scale;

        // Determine the viewport and draw rectangle (render area + scissor) of every wrap of the
        // viewport that reaches the framebuffer, and the draw rectangle that covers them all
        for (auto [viewport_rect, reachable_rect] : viewport_wraps) {
            if (flip_rect) {
                viewport_rect = viewport_rect.VerticalMirror(height);
                reachable_rect = reachable_rect.VerticalMirror(height);
            }

            Common::Rectangle<u32> rect;
            rect.left = std::clamp<s32>(static_cast<s32>(surfaces_rect.left) +
                                            reachable_rect.left * res_scale,
                                        surfaces_rect.left, surfaces_rect.right);
            rect.top = std::clamp<s32>(static_cast<s32>(surfaces_rect.bottom) +
                                           reachable_rect.top * res_scale,
                                       surfaces_rect.bottom, surfaces_rect.top);
            rect.right = std::clamp<s32>(static_cast<s32>(surfaces_rect.left) +
                                             reachable_rect.right * res_scale,
                                         surfaces_rect.left, surfaces_rect.right);
            rect.bottom = std::clamp<s32>(static_cast<s32>(surfaces_rect.bottom) +
                                              reachable_rect.bottom * res_scale,
                                          surfaces_rect.bottom, surfaces_rect.top);
            if (rect.GetWidth() == 0 || rect.GetHeight() == 0) {
                continue;
            }

            ViewportPlacement& placement = placements.emplace_back();
            placement.draw_rect = rect;
            ViewportInfo& viewport = placement.viewport;
            viewport.x = static_cast<s32>(surfaces_rect.left) + viewport_rect.left * res_scale;
            viewport.y = static_cast<s32>(surfaces_rect.bottom) + viewport_rect.bottom * res_scale;
            viewport.width = static_cast<s32>(viewport_rect.GetWidth() * res_scale);
            viewport.height = static_cast<s32>(viewport_rect.GetHeight() * res_scale);

            if (placements.size() == 1) {
                draw_rect = rect;
                continue;
            }
            draw_rect.left = std::min(draw_rect.left, rect.left);
            draw_rect.top = std::max(draw_rect.top, rect.top);
            draw_rect.right = std::max(draw_rect.right, rect.right);
            draw_rect.bottom = std::min(draw_rect.bottom, rect.bottom);
        }

        // Scissor checks are window-, not viewport-relative, which means that if the cached texture
        // sub-rect changes, the scissor bounds also need to be updated.
        scissor_rect.left = static_cast<s32>(surfaces_rect.left + regs.scissor_test.x1 * res_scale);
        scissor_rect.bottom =
            static_cast<s32>(surfaces_rect.bottom + regs.scissor_test.y1 * res_scale);

        // x2, y2 have +1 added to cover the entire pixel area, otherwise you might get cracks when
        // scaling or doing multisampling.
        scissor_rect.right =
            static_cast<s32>(surfaces_rect.left + (regs.scissor_test.x2 + 1) * res_scale);
        scissor_rect.top =
            static_cast<s32>(surfaces_rect.bottom + (regs.scissor_test.y2 + 1) * res_scale);

        if (flip_rect) {
            scissor_rect = scissor_rect.VerticalMirror(height);
        }
    }

    ~FramebufferHelper() {
        const Common::Rectangle draw_rect_unscaled{draw_rect / fb->Scale()};
        const auto invalidate = [&](SurfaceId surface_id, u32 level) {
            const auto& surface = res_cache->GetSurface(surface_id);
            const SurfaceInterval interval = surface.GetSubRectInterval(draw_rect_unscaled, level);
            const PAddr addr = boost::icl::first(interval);
            const u32 size = boost::icl::length(interval);
            res_cache->InvalidateRegion(addr, size, surface_id);
        };
        if (fb->color_id) {
            invalidate(fb->color_id, fb->color_level);
        }
        if (fb->depth_id) {
            invalidate(fb->depth_id, fb->depth_level);
        }
        res_cache->EndDebugDraw();
    }

    typename T::Framebuffer* Framebuffer() const noexcept {
        return fb;
    }

    Common::Rectangle<u32> DrawRect() const noexcept {
        return draw_rect;
    }

    Common::Rectangle<s32> Scissor() const noexcept {
        return scissor_rect;
    }

    // Usually only one placement is returned, sometimes two for an axis, rarely more.
    std::span<const ViewportPlacement> Placements() const noexcept {
        return placements;
    }

private:
    RasterizerCache<T>* res_cache;
    typename T::Framebuffer* fb;
    Common::Rectangle<s32> scissor_rect;
    Common::Rectangle<u32> draw_rect;
    boost::container::static_vector<ViewportPlacement, 25> placements;
};

} // namespace VideoCore

namespace std {
template <>
struct hash<VideoCore::FramebufferParams> {
    std::size_t operator()(const VideoCore::FramebufferParams& params) const noexcept {
        return params.Hash();
    }
};
} // namespace std
