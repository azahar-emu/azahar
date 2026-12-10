// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <bit>
#include <vector>
#include "audio_core/interpolate.h"
#include "audio_core/polyphase_tables.h"

namespace AudioCore::AudioInterp {

// Calculations are done in fixed point with 24 fractional bits.
constexpr u64 scale_factor = 1 << 24;
constexpr u64 scale_mask = scale_factor - 1;

/// Here we step over the input in steps of rate, until we consume all of the input.
/// Four adjacent samples are passed to fn each step, the first one being x[n-1].
template <typename Function>
static void StepOverSamples(State& state, StereoBuffer16& input, u32 step_size,
                            StereoFrame16& output, std::size_t& outputi, Function fn) {
    if (input.empty())
        return;

    // Indexing a deque is slow, so copy the samples to contiguous memory first.
    std::vector<std::array<s16, 2>> samples;
    samples.reserve(input.size() + 3);
    samples.insert(samples.end(), {state.xn3, state.xn2, state.xn1});
    samples.insert(samples.end(), input.begin(), input.end());

    u64 fposition = state.fposition;
    std::size_t inputi = 0;

    while (outputi < output.size()) {
        inputi = static_cast<std::size_t>(fposition / scale_factor);

        if (inputi + 3 >= samples.size()) {
            inputi = samples.size() - 3;
            break;
        }

        u64 fraction = fposition & scale_mask;
        output[outputi++] = fn(fraction, samples[inputi], samples[inputi + 1],
                               samples[inputi + 2], samples[inputi + 3]);

        fposition += step_size;
    }

    state.xn3 = samples[inputi];
    state.xn2 = samples[inputi + 1];
    state.xn1 = samples[inputi + 2];
    state.fposition = fposition - inputi * scale_factor;

    input.erase(input.begin(), std::next(input.begin(), inputi));
}

void None(State& state, StereoBuffer16& input, u32 step, StereoFrame16& output,
          std::size_t& outputi) {
    StepOverSamples(state, input, step, output, outputi,
                    [](u64 fraction, const auto& xm1, const auto& x0, const auto& x1,
                       const auto& x2) { return x0; });
}

void Linear(State& state, StereoBuffer16& input, u32 step, StereoFrame16& output,
            std::size_t& outputi) {
    StepOverSamples(state, input, step, output, outputi,
                    [](u64 fraction, const auto& xm1, const auto& x0, const auto& x1,
                       const auto& x2) {
                        // The firmware uses the top 16 bits of the fraction and floors the
                        // product, the delta saturates.
                        const s32 fraction16 = static_cast<s32>(fraction >> 8);
                        std::array<s16, 2> out;
                        for (std::size_t i = 0; i < 2; i++) {
                            const s32 delta = std::clamp<s32>(x1[i] - x0[i], -32768, 32767);
                            out[i] = static_cast<s16>(x0[i] + ((fraction16 * delta) >> 16));
                        }
                        return out;
                    });
}

void Polyphase(State& state, StereoBuffer16& input, u32 step, u8 table, StereoFrame16& output,
               std::size_t& outputi) {
    if (table >= PolyphaseTables.size()) {
        // On hardware, other tables read OOB DSP data. This is not emulated and we play silence instead.
        StepOverSamples(state, input, step, output, outputi,
                        [](u64 fraction, const auto& xm1, const auto& x0, const auto& x1,
                           const auto& x2) { return std::array<s16, 2>{}; });
        return;
    }
    StepOverSamples(state, input, step, output, outputi,
                    [&filters = PolyphaseTables[table]](u64 fraction, const auto& xm1,
                                                        const auto& x0, const auto& x1,
                                                        const auto& x2) {
                        // The phase is the top 7 bits of the fraction.
                        const auto& taps = filters[fraction >> 17];
                        std::array<s16, 2> out;
                        for (std::size_t i = 0; i < 2; i++) {
                            const s32 sum = taps[0] * xm1[i] + taps[1] * x0[i] + taps[2] * x1[i] +
                                            taps[3] * x2[i];
                            out[i] = static_cast<s16>(std::clamp<s32>(sum >> 15, -32768, 32767));
                        }
                        return out;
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
    state.xn3 = {};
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
