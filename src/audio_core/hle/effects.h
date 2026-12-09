// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <cstddef>
#include <vector>
#include <boost/serialization/array.hpp>
#include <boost/serialization/vector.hpp>
#include "audio_core/audio_types.h"
#include "audio_core/hle/shared_memory.h"
#include "common/common_types.h"

// Both effects reproduce the DSP firmware's fixed point arithmetic bit for bit.
// The firmware keeps the delay lines in the work buffers the application provides. They are kept
// in HLE instead. The firmware outputs silence until a line has been filled after a reset.

namespace AudioCore::HLE {

/// A delay line of whole audio frames for the four channels.
class EffectLine final {
public:
    /// Sets the length and clears the line.
    void Reset(u16 frame_count);

    s32 Read(std::size_t channel) const {
        return buffer[channel][pos];
    }
    void Write(std::size_t channel, s64 value) {
        buffer[channel][pos] = static_cast<s32>(value);
    }
    void Advance() {
        pos = (pos + 1) % buffer[0].size();
    }

private:
    // Limits the memory a garbage frame count could allocate (not a real hardware limit).
    static constexpr u32 max_samples = 4 * native_sample_rate;

    std::array<std::vector<s32>, 4> buffer{};
    std::size_t pos = 0;

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & buffer;
        ar & pos;
    }
    friend class boost::serialization::access;
};

/**
 * Delay effect, the echo of DspConfiguration::DelayEffect.
 *
 *      y[n] = line[n - N]
 *      line[n] = (a * (x[n] - g * y[n]) + b * line[n - 1]) / 128
 */
class DelayEffect final {
public:
    DelayEffect() {
        Configure({});
    }

    void ParseConfig(DspConfiguration::DelayEffect& config, std::size_t index);

    void ProcessFrame(QuadFrame32& frame);

    bool IsEnabled() const {
        return enabled;
    }

private:
    void Configure(const DspConfiguration::DelayEffect& config);

    bool enabled = false;
    u16 channels = 0;
    s16 g = 0;
    s16 a = 0;
    s16 b = 0;

    EffectLine line;
    // b * line[n - 1] per channel
    std::array<s32, 4> feedback{};

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & enabled;
        ar & channels;
        ar & g;
        ar & a;
        ar & b;
        ar & line;
        ar & feedback;
    }
    friend class boost::serialization::access;
};

/**
 * Reverb effect.
 *
 * The input goes into two delay lines, the early delay and the pre-delay.
 *
 * The pre-delay output feeds two comb filters. Each one is a delay line whose output is scaled by
 * its comb coefficient and added back to its input. The output of comb 1 is subtracted from the
 * output of comb 0.
 *
 * That difference goes through an all-pass filter, then through a low-pass filter that computes
 * a * x[n] + b * y[n - 1].
 *
 * The result is the low-pass output times fused_g plus the early delay output times early_g.
 */
class ReverbEffect final {
public:
    ReverbEffect() {
        Configure({});
    }

    void ParseConfig(DspConfiguration::ReverbEffect& config, std::size_t index);

    void ProcessFrame(QuadFrame32& frame);

    bool IsEnabled() const {
        return enabled;
    }

private:
    void Configure(const DspConfiguration::ReverbEffect& config);

    bool enabled = false;
    u16 channels = 0;
    s16 early_g = 0;
    s16 fused_g = 0;
    s16 all_pass_coef = 0;
    std::array<s16, 2> comb_coef{};
    s16 a = 0;
    s16 b = 0;

    EffectLine early_delay;
    EffectLine pre_delay;
    std::array<EffectLine, 2> comb;
    EffectLine all_pass;
    // b * low-pass output, per channel
    std::array<s32, 4> low_pass_feedback{};

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & enabled;
        ar & channels;
        ar & early_g;
        ar & fused_g;
        ar & all_pass_coef;
        ar & comb_coef;
        ar & a;
        ar & b;
        ar & early_delay;
        ar & pre_delay;
        ar & comb;
        ar & all_pass;
        ar & low_pass_feedback;
    }
    friend class boost::serialization::access;
};

} // namespace AudioCore::HLE
