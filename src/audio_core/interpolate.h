// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <vector>
#include <boost/serialization/array.hpp>
#include <boost/serialization/vector.hpp>
#include "audio_core/audio_types.h"
#include "common/common_types.h"

namespace AudioCore::AudioInterp {

using Sample = std::array<s16, 2>;

struct State {
    /// Three historical samples. Only polyphase interpolation reads x[n-3].
    std::array<s16, 2> xn1 = {}; ///< x[n-1]
    std::array<s16, 2> xn2 = {}; ///< x[n-2]
    std::array<s16, 2> xn3 = {}; ///< x[n-3]
    /// Current fractional position.
    u64 fposition = 0;
};

/**
 * A queue of signed PCM16 stereo samples in contiguous memory. Three free samples are always kept
 * in front of the queue, so that the interpolator can read its history and the input as one array
 * (WithHistory).
 */
class SampleQueue final {
public:
    static constexpr std::size_t history_size = 3;

    std::size_t size() const {
        return samples.size() - head;
    }
    bool empty() const {
        return size() == 0;
    }
    Sample* data() {
        return samples.data() + head;
    }
    Sample& operator[](std::size_t index) {
        return samples[head + index];
    }
    Sample& front() {
        return samples[head];
    }

    /**
     * Places the interpolator's history in the free samples in front of the queue.
     * @return The history, oldest sample first, followed by the queued samples.
     */
    std::span<const Sample> WithHistory(const State& state) {
        Sample* const history = data() - history_size;
        history[0] = state.xn3;
        history[1] = state.xn2;
        history[2] = state.xn1;
        return {history, history_size + size()};
    }

    void clear() {
        samples.resize(history_size);
        head = history_size;
    }
    void pop_front(std::size_t count = 1) {
        head += count;
    }
    /// Removes samples from the back, or appends silent ones.
    void resize(std::size_t count) {
        samples.resize(head + count);
    }
    /// Appends count samples and returns a span to them for the caller to fill.
    std::span<Sample> Append(std::size_t count) {
        if (head > history_size) {
            const std::size_t live = size();
            std::copy(samples.begin() + head, samples.end(), samples.begin() + history_size);
            head = history_size;
            samples.resize(history_size + live);
        }
        const std::size_t offset = samples.size();
        samples.resize(offset + count);
        return {samples.data() + offset, count};
    }

private:
    std::vector<Sample> samples = std::vector<Sample>(history_size);
    std::size_t head = history_size;

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & samples;
        ar & head;
    }
    friend class boost::serialization::access;
};

/**
 * No interpolation. This is equivalent to a zero-order hold. There is a two-sample predelay.
 * @param state Interpolation state.
 * @param input Input buffer.
 * @param step Input samples per output sample, with 24 fractional bits.
 * @param output The resampled audio buffer.
 * @param outputi The index of output to start writing to.
 */
void None(State& state, SampleQueue& input, u32 step, StereoFrame16& output, std::size_t& outputi);

/**
 * Linear interpolation. This is equivalent to a first-order hold. There is a two-sample predelay.
 * @param state Interpolation state.
 * @param input Input buffer.
 * @param step Input samples per output sample, with 24 fractional bits.
 * @param output The resampled audio buffer.
 * @param outputi The index of output to start writing to.
 */
void Linear(State& state, SampleQueue& input, u32 step, StereoFrame16& output,
            std::size_t& outputi);

/**
 * Polyphase interpolation with 4 tap filters. There is a two sample predelay.
 * @param state Interpolation state.
 * @param input Input buffer.
 * @param step Input samples per output sample, with 24 fractional bits.
 * @param table The firmware's filter table, 0 to 2.
 * @param output The resampled audio buffer.
 * @param outputi The index of output to start writing to.
 */
void Polyphase(State& state, SampleQueue& input, u32 step, u8 table, StereoFrame16& output,
               std::size_t& outputi);

/**
 * @param state Interpolation state.
 * @param step Step, as given to None, Linear or Polyphase.
 * @param output_count Number of samples to produce.
 * @return Number of input samples, after the two historical samples, needed to produce
 *         output_count samples.
 */
std::size_t InputSamplesNeeded(const State& state, u32 step, std::size_t output_count);

/**
 * Clears the historical samples.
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
