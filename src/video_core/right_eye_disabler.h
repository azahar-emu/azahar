// Copyright 2024-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include "common/common_types.h"

namespace Pica {
struct DisplayTransferConfig;
}

namespace VideoCore {
class GPU;

/**
 * Skips the rendering of the right eye, controlled by a setting.
 *
 * In stereoscopic mode games draw each eye into a render target and copy the image to the
 * corresponding framebuffer with a display transfer. Many of them do so even with 3D disabled,
 * and on emulator with a non 3D capable screen that causes a lot of GPU work to be lost.
 *
 * A transfer to a right eye framebuffer shows which target holds the right eye, in one of three
 * layouts.
 *
 * Shared: both eyes are drawn into the same target, one after the other, and copied from the
 * same place. The draws and fills to that target between the transfer to a left eye
 * framebuffer and the next transfer to a right eye framebuffer are skipped. The target then
 * still holds the left eye, which the right eye transfer copies.
 *
 * Separate: the right eye has a target of its own, never copied to a left eye framebuffer.
 * Its draws and whole fills are skipped.
 *
 * Split: both eyes are in one large target, side by side, and copied from different places in it.
 * The draws whose viewport lands in the right eye part are skipped. Fills are kept, as they
 * cover both parts.
 *
 * Command lists are always processed, so the register state they set is kept.
 */
class RightEyeDisabler {
public:
    explicit RightEyeDisabler(GPU& gpu) : gpu{gpu} {}

    void SetEnabled(bool enable);

    /// Resets the state that what was guessed from the game and stops skipping.
    void Reset();

    void OnTopScreenSwap(PAddr left, PAddr right);

    void OnDisplayTransfer(const Pica::DisplayTransferConfig& config);

    void OnTextureCopy(PAddr input);

    bool ShouldAllowFill(PAddr start, PAddr end) const;

private:
    enum class Layout { None, Shared, Separate, Split };

    void SetActive(bool enable);
    void ResetEye();
    void UpdateSkippedDraws();

    GPU& gpu;

    bool enabled = true;
    bool active = false;

    std::array<PAddr, 4> left_buffers{};
    std::array<PAddr, 4> right_buffers{};
    u32 left_next = 0;
    u32 right_next = 0;

    std::array<PAddr, 4> left_targets{};
    u32 left_target_next = 0;
    PAddr left_input = 0;

    PAddr eye_input = 0;
    PAddr eye_color_buffer = 0;
    u32 eye_color_buffer_size = 0;
    PAddr eye_depth_buffer = 0;
    u32 eye_viewport_height = 0;
    s32 eye_viewport_y = 0;

    Layout layout = Layout::None;
    Layout eye_candidate = Layout::None;
    bool eye_window = false;
    bool eye_read = false;

    bool skipping = false;
};
} // namespace VideoCore
