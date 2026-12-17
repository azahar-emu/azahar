// Copyright 2015-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <optional>
#include "common/common_types.h"
#include "video_core/rasterizer_cache/surface_debug.h"

namespace Pica {
struct OutputVertex;
}

namespace Pica {
struct DisplayTransferConfig;
struct MemoryFillConfig;
} // namespace Pica

namespace VideoCore {

enum class LoadCallbackStage {
    Prepare,
    Preload,
    Decompile,
    Build,
    Complete,
};
using DiskResourceLoadCallback =
    std::function<void(LoadCallbackStage, std::size_t, std::size_t, const std::string&)>;

class RasterizerInterface {
public:
    virtual ~RasterizerInterface() = default;

    /// Queues the primitive formed by the given vertices for rendering
    virtual void AddTriangle(const Pica::OutputVertex& v0, const Pica::OutputVertex& v1,
                             const Pica::OutputVertex& v2) = 0;

    /// Draw the current batch of triangles
    virtual void DrawTriangles() = 0;

    /// Notify rasterizer that all caches should be flushed to 3DS memory
    virtual void FlushAll() = 0;

    /// Notify rasterizer that any caches of the specified region should be flushed to 3DS memory
    virtual void FlushRegion(PAddr addr, u32 size) = 0;

    /// Notify rasterizer that any caches of the specified region should be invalidated
    virtual void InvalidateRegion(PAddr addr, u32 size) = 0;

    /// Notify rasterizer that any caches of the specified region should be flushed to 3DS memory
    /// and invalidated
    virtual void FlushAndInvalidateRegion(PAddr addr, u32 size) = 0;

    /// Removes as much state as possible from the rasterizer in preparation for a save/load state
    virtual void ClearAll(bool flush) = 0;

    /// Attempt to use a faster method to perform a display transfer with is_texture_copy = 0
    virtual bool AccelerateDisplayTransfer(const Pica::DisplayTransferConfig&) {
        return false;
    }

    /// Attempt to use a faster method to perform a display transfer with is_texture_copy = 1
    virtual bool AccelerateTextureCopy(const Pica::DisplayTransferConfig&) {
        return false;
    }

    /// Attempt to use a faster method to fill a region
    virtual bool AccelerateFill(const Pica::MemoryFillConfig&) {
        return false;
    }

    /// Called when GSP updates GPUREG_GAS_ACCMAX from the gas accumulation feedback. Returns true
    /// when the feedback is on the host GPU, and the GPUREG_GAS_ACCMAX register has been updated.
    virtual bool UpdateGasAccMax() {
        return false;
    }

    /// Writes the gas accumulation feedback kept by the host GPU back to the PICA registers
    virtual void SyncGasFeedback() {}

    /// Attempt to draw using hardware shaders
    virtual bool AccelerateDrawBatch([[maybe_unused]] bool is_indexed) {
        return false;
    }

    virtual void LoadDefaultDiskResources(
        [[maybe_unused]] const std::atomic_bool& stop_loading,
        [[maybe_unused]] const DiskResourceLoadCallback& callback) {}

    virtual void SwitchDiskResources([[maybe_unused]] u64 title_id) {}

#ifdef ENABLE_FREECAM
    virtual void SetFreeCam([[maybe_unused]] const std::array<f32, 16>& matrix,
                            [[maybe_unused]] bool skip_2d) {}
#endif

    /// Returns true when the emulator crashed the last time it loaded the disk resources of the
    /// title, so loading them again may crash it again.
    virtual bool DiskResourcesLoadCrashed([[maybe_unused]] u64 title_id) {
        return false;
    }

#ifdef ENABLE_SURFACE_VIEWER
    virtual void SetSurfaceDebugTracking([[maybe_unused]] bool enabled) {}

    /// Returns a copy of the state of the surface cache, if the rasterizer has one
    virtual std::optional<SurfaceCacheDebugInfo> GetSurfaceDebugInfo() {
        return std::nullopt;
    }

    /// Reads back a level of a cached surface for debugging, at its resolution scale if upscaled
    virtual SurfaceDebugImage ReadSurfaceForDebug([[maybe_unused]] u32 index,
                                                  [[maybe_unused]] const SurfaceParams& params,
                                                  [[maybe_unused]] u32 level,
                                                  [[maybe_unused]] bool upscaled) {
        return {.error = "The renderer has no surface cache"};
    }

    /// Replaces the texture of a cached surface with a PNG, for debugging
    virtual SurfaceDebugResult ImportSurfaceForDebug([[maybe_unused]] u32 index,
                                                     [[maybe_unused]] const SurfaceParams& params,
                                                     [[maybe_unused]] const std::string& path,
                                                     [[maybe_unused]] bool upscaled) {
        return {.error = "The renderer has no surface cache"};
    }

    /// Stops replacing a cached surface with an imported PNG
    virtual SurfaceDebugResult RevertSurfaceImportForDebug(
        [[maybe_unused]] u32 index, [[maybe_unused]] const SurfaceParams& params) {
        return {.error = "The renderer has no surface cache"};
    }

    /// Saves a level of a cached surface to the custom texture pack of the running title
    virtual SurfaceDebugResult SaveSurfaceToPackForDebug(
        [[maybe_unused]] u32 index, [[maybe_unused]] const SurfaceParams& params,
        [[maybe_unused]] u32 level) {
        return {.error = "The renderer has no surface cache"};
    }
#endif

    static void SetSwitchDiskResourcesCallback(const DiskResourceLoadCallback& callback) {
        switch_disk_resources_callback = callback;
    }

    void SetAccurateMul(bool accurate_mul_) {
        accurate_mul = accurate_mul_;
    }

    void SetAccurateColorTruncation(bool color_truncation) {
        accurate_color_truncation = color_truncation;
    }

protected:
    bool accurate_mul = false;
    bool accurate_color_truncation = false;

    // Rasterizer gets destroyed on reboot, so make the callback
    // static until a better solution is found.
    static DiskResourceLoadCallback switch_disk_resources_callback;
};
} // namespace VideoCore
