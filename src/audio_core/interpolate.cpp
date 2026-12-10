// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <bit>
#include "audio_core/interpolate.h"

namespace AudioCore::AudioInterp {

// Calculations are done in fixed point with 24 fractional bits.
constexpr u64 scale_factor = 1 << 24;
constexpr u64 scale_mask = scale_factor - 1;

/// Here we step over the input in steps of rate, until we consume all of the input.
/// Three adjacent samples are passed to fn each step.
template <typename Function>
static void StepOverSamples(State& state, StereoBuffer16& input, u32 step_size,
                            StereoFrame16& output, std::size_t& outputi, Function fn) {
    if (input.empty())
        return;

    input.insert(input.begin(), {state.xn2, state.xn1});

    u64 fposition = state.fposition;
    std::size_t inputi = 0;

    while (outputi < output.size()) {
        inputi = static_cast<std::size_t>(fposition / scale_factor);

        if (inputi + 2 >= input.size()) {
            inputi = input.size() - 2;
            break;
        }

        u64 fraction = fposition & scale_mask;
        output[outputi++] = fn(fraction, input[inputi], input[inputi + 1], input[inputi + 2]);

        fposition += step_size;
    }

    state.xn2 = input[inputi];
    state.xn1 = input[inputi + 1];
    state.fposition = fposition - inputi * scale_factor;

    input.erase(input.begin(), std::next(input.begin(), inputi + 2));
}

void None(State& state, StereoBuffer16& input, u32 step, StereoFrame16& output,
          std::size_t& outputi) {
    StepOverSamples(
        state, input, step, output, outputi,
        [](u64 fraction, const auto& x0, const auto& x1, const auto& x2) { return x0; });
}

void Linear(State& state, StereoBuffer16& input, u32 step, StereoFrame16& output,
            std::size_t& outputi) {
    // Note on accuracy: Some values that this produces are +/- 1 from the actual firmware.
    StepOverSamples(state, input, step, output, outputi,
                    [](u64 fraction, const auto& x0, const auto& x1, const auto& x2) {
                        // This is a saturated subtraction. (Verified by black-box fuzzing.)
                        s64 delta0 = std::clamp<s64>(x1[0] - x0[0], -32768, 32767);
                        s64 delta1 = std::clamp<s64>(x1[1] - x0[1], -32768, 32767);

                        return std::array<s16, 2>{
                            static_cast<s16>(x0[0] + fraction * delta0 / scale_factor),
                            static_cast<s16>(x0[1] + fraction * delta1 / scale_factor),
                        };
                    });
}

std::size_t InputSamplesNeeded(const State& state, u32 step, std::size_t output_count) {
    if (output_count == 0) {
        return 0;
    }
    const u64 last_position = state.fposition + (output_count - 1) * u64{step};
    return static_cast<std::size_t>(last_position / scale_factor) + 1;
}

bool ClearHistory(State& state) {
    state.xn1 = {};
    state.xn2 = {};
    if (state.fposition < scale_factor) {
        return false;
    }
    state.fposition -= scale_factor;
    return true;
}

u32 RateToStep(float rate) {
    // This function converts the provided rate float to the integer step as firmware does.
    // The firmware converts the float to an 8.24 fixed point step using integer operations, so
    // large rates wrap modulo 2^32. The step is at least one input sample per frame, so negative,
    // non-finite and huge rates (which convert to a step of 0) are converted to one. Only a rate of
    // exactly +0.0 stalls the source. A float to integer cast is undefined for these values, so the
    // bits are converted directly.

    const u32 rate_bits = std::bit_cast<u32>(rate);
    constexpr u32 min_step = static_cast<u32>(scale_factor / 160);
    if (rate_bits == 0) {
        return 0;
    }
    // IEEE 754 magic
    const u32 exponent = (rate_bits >> 23) & 0xFF;
    u64 step = 0;
    if ((rate_bits >> 31) == 0 && exponent != 0 && exponent != 0xFF) {
        // rate * 2^24 is the 24-bit mantissa shifted by exponent - 126.
        const u64 mantissa = (rate_bits & 0x7FFFFF) | 0x800000;
        const s32 shift = static_cast<s32>(exponent) - 126;
        if (shift < 0) {
            step = shift > -32 ? mantissa >> -shift : 0;
        } else if (shift < 32) {
            step = (mantissa << shift) & 0xFFFFFFFF;
        }
    }
    return std::max(static_cast<u32>(step), min_step);
}

} // namespace AudioCore::AudioInterp
