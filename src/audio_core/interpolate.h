// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <deque>
#include "audio_core/audio_types.h"
#include "common/common_types.h"

namespace AudioCore::AudioInterp {

/// A variable length buffer of signed PCM16 stereo samples.
using StereoBuffer16 = std::deque<std::array<s16, 2>>;

struct State {
    /// Two historical samples.
    std::array<s16, 2> xn1 = {}; ///< x[n-1]
    std::array<s16, 2> xn2 = {}; ///< x[n-2]
    /// Current fractional position.
    u64 fposition = 0;
};

/**
 * No interpolation. This is equivalent to a zero-order hold. There is a two-sample predelay.
 * @param state Interpolation state.
 * @param input Input buffer.
 * @param step Input samples per output sample, with 24 fractional bits.
 * @param output The resampled audio buffer.
 * @param outputi The index of output to start writing to.
 */
void None(State& state, StereoBuffer16& input, u32 step, StereoFrame16& output,
          std::size_t& outputi);

/**
 * Linear interpolation. This is equivalent to a first-order hold. There is a two-sample predelay.
 * @param state Interpolation state.
 * @param input Input buffer.
 * @param step Input samples per output sample, with 24 fractional bits.
 * @param output The resampled audio buffer.
 * @param outputi The index of output to start writing to.
 */
void Linear(State& state, StereoBuffer16& input, u32 step, StereoFrame16& output,
            std::size_t& outputi);

/**
 * @param state Interpolation state.
 * @param step Step, as given to None or Linear.
 * @param output_count Number of samples to produce.
 * @return Number of input samples, after the two historical samples, needed to produce
 *         output_count samples.
 */
std::size_t InputSamplesNeeded(const State& state, u32 step, std::size_t output_count);

/**
 * Clears the two historical samples.
 * @param state Interpolation state.
 * @return Whether the position has moved past the next input sample.
 */
bool ClearHistory(State& state);

/**
 * Converts a source's rate multiplier to the step the DSP firmware uses.
 * @param rate The rate multiplier.
 * @return The step, with 24 fractional bits.
 */
u32 RateToStep(float rate);

} // namespace AudioCore::AudioInterp
