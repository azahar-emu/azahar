// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include "common/settings.h"
#include "right_eye_disabler.h"
#include "video_core/gpu.h"
#include "video_core/gpu_impl.h"

namespace VideoCore {

namespace {

template <std::size_t N>
void Register(std::array<PAddr, N>& buffers, u32& next, PAddr address) {
    if (address != 0 && std::find(buffers.begin(), buffers.end(), address) == buffers.end()) {
        buffers[next] = address;
        next = (next + 1) % N;
    }
}

template <std::size_t N>
bool AnyWithin(const std::array<PAddr, N>& buffers, PAddr start, PAddr end) {
    return std::any_of(buffers.begin(), buffers.end(), [start, end](PAddr address) {
        return address != 0 && address >= start && address < end;
    });
}

u32 TransferBytesPerPixel(Pica::PixelFormat format) {
    switch (format) {
    case Pica::PixelFormat::RGB8:
        return 3;
    case Pica::PixelFormat::RGB565:
    case Pica::PixelFormat::RGB5A1:
    case Pica::PixelFormat::RGBA4:
        return 2;
    default:
        return 4;
    }
}

} // Anonymous namespace

void RightEyeDisabler::SetEnabled(bool enable) {
    enabled = enable;
    if (!enabled) {
        SetActive(false);
    }
}

void RightEyeDisabler::SetActive(bool enable) {
    if (active == enable) {
        return;
    }
    Reset();
    active = enable;
    gpu.impl->pica.SetTrackDrawnTargets(active);
}

void RightEyeDisabler::Reset() {
    left_buffers = {};
    right_buffers = {};
    left_next = 0;
    right_next = 0;
    left_targets = {};
    left_target_next = 0;
    left_input = 0;
    ResetEye();
}

void RightEyeDisabler::ResetEye() {
    layout = Layout::None;
    eye_candidate = Layout::None;
    eye_window = false;
    eye_read = false;
    eye_input = 0;
    eye_color_buffer = 0;
    eye_color_buffer_size = 0;
    eye_depth_buffer = 0;
    eye_viewport_height = 0;
    eye_viewport_y = 0;
    skipping = false;
    UpdateSkippedDraws();
}

void RightEyeDisabler::OnTopScreenSwap(PAddr left, PAddr right) {
    // Nothing is tracked in 2D mode, where the game draws no right eye.
    SetActive(enabled && Settings::values.disable_right_eye_render.GetValue() && right != 0 &&
              right != left);
    if (!active) {
        return;
    }

    skipping = layout == Layout::Separate || layout == Layout::Split;
    eye_window = false;
    UpdateSkippedDraws();

    Register(left_buffers, left_next, left);
    if (std::find(left_buffers.begin(), left_buffers.end(), right) == left_buffers.end()) {
        Register(right_buffers, right_next, right);
    }
}

void RightEyeDisabler::OnDisplayTransfer(const Pica::DisplayTransferConfig& config) {
    if (!active) {
        return;
    }

    const PAddr input = config.GetPhysicalInputAddress();
    const PAddr output = config.GetPhysicalOutputAddress();
    const PAddr output_end = output + config.output_width * config.output_height *
                                          TransferBytesPerPixel(config.output_format);
    // The input may start some rows into the target.
    const auto target = gpu.impl->pica.FindDrawnTarget(input);

    if (AnyWithin(left_buffers, output, output_end)) {
        Register(left_targets, left_target_next, target ? target->color_buffer : input);
        left_input = input;
        if (eye_color_buffer != 0 && input == eye_input) {
            eye_window = true;
            if (layout == Layout::Shared) {
                skipping = true;
                UpdateSkippedDraws();
            }
        }
        return;
    }

    if (!AnyWithin(right_buffers, output, output_end)) {
        return;
    }
    if (!target) {
        ResetEye();
        return;
    }

    const bool again = target->color_buffer == eye_color_buffer && input == eye_input && !eye_read;
    const bool copied_to_left = std::find(left_targets.begin(), left_targets.end(),
                                          target->color_buffer) != left_targets.end();
    const bool left_in_target = left_input >= target->color_buffer &&
                                left_input < target->color_buffer + target->color_buffer_size;
    if (!copied_to_left) {
        eye_candidate = Layout::Separate;
    } else if (left_in_target && left_input != input) {
        eye_candidate = Layout::Split;
    } else {
        eye_candidate = Layout::Shared;
    }
    layout = again ? eye_candidate : Layout::None;
    eye_window = false;
    eye_read = false;

    eye_input = input;
    eye_color_buffer = target->color_buffer;
    eye_color_buffer_size = target->color_buffer_size;
    eye_depth_buffer = target->depth_buffer;
    eye_viewport_height = target->viewport_height;

    const s32 row = static_cast<s32>((input - target->color_buffer) / target->stride);
    eye_viewport_y = target->height - row - target->viewport_rows;

    skipping = layout == Layout::Separate || layout == Layout::Split;
    UpdateSkippedDraws();
}

void RightEyeDisabler::OnTextureCopy(PAddr input) {
    if (!active || eye_color_buffer == 0) {
        return;
    }
    const bool in_color =
        input >= eye_color_buffer && input < eye_color_buffer + eye_color_buffer_size;
    const bool in_depth =
        input >= eye_depth_buffer && input < eye_depth_buffer + eye_color_buffer_size;
    if (!in_color && !in_depth) {
        return;
    }

    if (eye_candidate == Layout::Shared && !eye_window) {
        return;
    }

    eye_read = true;
    if (layout != Layout::None) {
        layout = Layout::None;
        skipping = false;
        UpdateSkippedDraws();
    }
}

bool RightEyeDisabler::ShouldAllowFill(PAddr start, PAddr end) const {
    if (!skipping || layout == Layout::Split) {
        return true;
    }
    if (start == eye_color_buffer) {
        return end - start < eye_color_buffer_size;
    }

    return layout == Layout::Separate || start != eye_depth_buffer;
}

void RightEyeDisabler::UpdateSkippedDraws() {
    gpu.impl->pica.SetSkippedDraws({
        .color_buffer = skipping ? eye_color_buffer : 0,
        .viewport_height = eye_viewport_height,
        .check_viewport_y = layout == Layout::Split,
        .viewport_y = eye_viewport_y,
    });
}

} // namespace VideoCore
