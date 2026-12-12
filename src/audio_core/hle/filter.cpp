// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <array>
#include <cstddef>
#include "audio_core/hle/common.h"
#include "audio_core/hle/filter.h"
#include "audio_core/hle/shared_memory.h"
#include "common/common_types.h"

namespace AudioCore::HLE {

void SourceFilters::Reset() {
    Enable(false, false);
    simple_filter.Reset();
    biquad_filter.Reset();
}

void SourceFilters::Enable(bool simple, bool biquad) {
    simple_filter_enabled = simple;
    biquad_filter_enabled = biquad;
}

void SourceFilters::Configure(SourceConfiguration::Configuration::SimpleFilter config) {
    simple_filter.Configure(config);
}

void SourceFilters::Configure(SourceConfiguration::Configuration::BiquadFilter config) {
    biquad_filter.Configure(config);
}

void SourceFilters::ProcessFrame(StereoFrame16& frame) {
    if (!simple_filter_enabled && !biquad_filter_enabled)
        return;

    // A mono source has the same sample in both channels. If both channels of the enabled
    // filters have the same state too, the channels stay equal and only one is filtered.
    const bool mono =
        std::all_of(frame.begin(), frame.end(),
                    [](const std::array<s16, 2>& sample) { return sample[0] == sample[1]; }) &&
        (!biquad_filter_enabled || biquad_filter.ChannelsEqual()) &&
        (!simple_filter_enabled || simple_filter.ChannelsEqual());

    const std::size_t channels = mono ? 1 : 2;
    for (std::size_t channel = 0; channel < channels; channel++) {
        if (biquad_filter_enabled) {
            biquad_filter.ProcessChannel(frame, channel);
        }
        if (simple_filter_enabled) {
            simple_filter.ProcessChannel(frame, channel);
        }
    }

    if (mono) {
        for (auto& sample : frame) {
            sample[1] = sample[0];
        }
        if (biquad_filter_enabled) {
            biquad_filter.CopyChannel0();
        }
        if (simple_filter_enabled) {
            simple_filter.CopyChannel0();
        }
    }
}

// SimpleFilter

void SourceFilters::SimpleFilter::Reset() {
    y1.fill(0);
    // Configure as passthrough.
    a1 = 0;
    b0 = 1 << 15;
}

void SourceFilters::SimpleFilter::Configure(
    SourceConfiguration::Configuration::SimpleFilter config) {

    a1 = config.a1;
    b0 = config.b0;
}

void SourceFilters::SimpleFilter::ProcessChannel(StereoFrame16& frame, std::size_t channel) {
    s16 y = y1[channel];
    for (auto& sample : frame) {
        const s32 tmp = (b0 * sample[channel] + a1 * y) >> 15;
        y = Saturate16(tmp);
        sample[channel] = y;
    }
    y1[channel] = y;
}

bool SourceFilters::SimpleFilter::ChannelsEqual() const {
    return y1[0] == y1[1];
}

void SourceFilters::SimpleFilter::CopyChannel0() {
    y1[1] = y1[0];
}

// BiquadFilter

void SourceFilters::BiquadFilter::Reset() {
    x1.fill(0);
    x2.fill(0);
    y1.fill(0);
    y2.fill(0);
    // Configure as passthrough.
    a1 = a2 = b1 = b2 = 0;
    b0 = 1 << 14;
}

void SourceFilters::BiquadFilter::Configure(
    SourceConfiguration::Configuration::BiquadFilter config) {

    a1 = config.a1;
    a2 = config.a2;
    b0 = config.b0;
    b1 = config.b1;
    b2 = config.b2;
}

void SourceFilters::BiquadFilter::ProcessChannel(StereoFrame16& frame, std::size_t channel) {
    s16 x1c = x1[channel];
    s16 x2c = x2[channel];
    s32 y1c = y1[channel];
    s32 y2c = y2[channel];
    for (auto& sample : frame) {
        const s16 x0 = sample[channel];
        const s64 acc = static_cast<s64>(b0) * x0 + static_cast<s64>(b1) * x1c +
                        static_cast<s64>(b2) * x2c + static_cast<s64>(a1) * y1c +
                        static_cast<s64>(a2) * y2c;
        const s32 y0 = Saturate32(acc) >> 14;
        sample[channel] = Saturate16(y0);
        x2c = x1c;
        x1c = x0;
        y2c = y1c;
        y1c = y0;
    }
    x1[channel] = x1c;
    x2[channel] = x2c;
    y1[channel] = y1c;
    y2[channel] = y2c;
}

bool SourceFilters::BiquadFilter::ChannelsEqual() const {
    return x1[0] == x1[1] && x2[0] == x2[1] && y1[0] == y1[1] && y2[0] == y2[1];
}

void SourceFilters::BiquadFilter::CopyChannel0() {
    x1[1] = x1[0];
    x2[1] = x2[0];
    y1[1] = y1[0];
    y2[1] = y2[0];
}

} // namespace AudioCore::HLE
