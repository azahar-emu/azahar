// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <bit>
#include "audio_core/interpolate.h"
#include "audio_core/polyphase_tables.h"

namespace AudioCore::AudioInterp {

// Calculations are done in fixed point with 24 fractional bits.
constexpr u64 scale_factor = 1 << 24;
constexpr u64 scale_mask = scale_factor - 1;

/// Produces count outputs from position fposition on and returns the position after them.
template <bool mono, typename Function>
static u64 Resample(const Sample* samples, u64 fposition, u32 step_size, std::size_t count,
                    Sample* output, Function fn) {
    for (std::size_t i = 0; i < count; i++) {
        const Sample* x = samples + fposition / scale_factor;
        const u64 fraction = fposition & scale_mask;
        if constexpr (mono) {
            const s16 value = fn(fraction, x, 0);
            output[i] = {value, value};
        } else {
            output[i] = {fn(fraction, x, 0), fn(fraction, x, 1)};
        }
        fposition += step_size;
    }
    return fposition;
}

/// Here we step over the input in steps of rate, until we consume all of the input.
/// fn gets four adjacent samples, the first one being x[n-1], and the channel.
template <typename Function>
static void StepOverSamples(State& state, SampleQueue& input, u32 step_size, StereoFrame16& output,
                            std::size_t& outputi, Function fn) {
    if (input.empty())
        return;

    const std::span<const Sample> samples = input.WithHistory(state);

    const u64 end = input.size() * scale_factor;
    const std::size_t available =
        state.fposition < end
            ? static_cast<std::size_t>((end - state.fposition + step_size - 1) / step_size)
            : 0;
    const std::size_t remaining = output.size() - outputi;
    const std::size_t count = std::min(available, remaining);

    // When both channels of every sample are equal, only one channel is computed.
    const bool mono = std::all_of(samples.begin(), samples.end(),
                                  [](const Sample& sample) { return sample[0] == sample[1]; });
    Sample* const out = output.data() + outputi;
    const u64 fposition =
        mono ? Resample<true>(samples.data(), state.fposition, step_size, count, out, fn)
             : Resample<false>(samples.data(), state.fposition, step_size, count, out, fn);
    outputi += count;

    // The samples before the next call history are removed from the queue.
    std::size_t consumed = 0;
    if (count < remaining) {
        consumed = input.size();
    } else if (count > 0) {
        consumed = static_cast<std::size_t>((fposition - step_size) / scale_factor);
    }
    const Sample* const history = samples.data() + consumed;
    state.xn3 = history[0];
    state.xn2 = history[1];
    state.xn1 = history[2];
    state.fposition = fposition - consumed * scale_factor;
    input.pop_front(consumed);
}

void None(State& state, SampleQueue& input, u32 step, StereoFrame16& output, std::size_t& outputi) {
    StepOverSamples(
        state, input, step, output, outputi,
        [](u64 fraction, const Sample* x, std::size_t channel) { return x[1][channel]; });
}

void Linear(State& state, SampleQueue& input, u32 step, StereoFrame16& output,
            std::size_t& outputi) {
    StepOverSamples(state, input, step, output, outputi,
                    [](u64 fraction, const Sample* x, std::size_t channel) {
                        // The firmware uses the top 16 bits of the fraction and floors the
                        // product, the delta saturates.
                        const s32 fraction16 = static_cast<s32>(fraction >> 8);
                        const s32 delta =
                            std::clamp<s32>(x[2][channel] - x[1][channel], -32768, 32767);
                        return static_cast<s16>(x[1][channel] + ((fraction16 * delta) >> 16));
                    });
}

void Polyphase(State& state, SampleQueue& input, u32 step, u8 table, StereoFrame16& output,
               std::size_t& outputi) {
    if (table >= PolyphaseTables.size()) {
        // On hardware, other tables read OOB DSP data. This is not emulated and we play silence
        // instead.
        StepOverSamples(state, input, step, output, outputi,
                        [](u64 fraction, const Sample* x, std::size_t channel) { return s16{0}; });
        return;
    }
    StepOverSamples(state, input, step, output, outputi,
                    [filters = PolyphaseTables[table].data()](u64 fraction, const Sample* x,
                                                              std::size_t channel) {
                        // The phase is the top 7 bits of the fraction.
                        const auto& taps = filters[fraction >> 17];
                        const s32 sum = taps[0] * x[0][channel] + taps[1] * x[1][channel] +
                                        taps[2] * x[2][channel] + taps[3] * x[3][channel];
                        return static_cast<s16>(std::clamp<s32>(sum >> 15, -32768, 32767));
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
