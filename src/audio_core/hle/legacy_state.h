// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <vector>
#include <boost/serialization/array.hpp>
#include <boost/serialization/binary_object.hpp>
#include <boost/serialization/deque.hpp>
#include <boost/serialization/priority_queue.hpp>
#include <boost/serialization/vector.hpp>
#include <queue>
#include "audio_core/audio_types.h"
#include "audio_core/hle/common.h"
#include "audio_core/hle/shared_memory.h"
#include "common/common_types.h"

/**
 * Serialized HLE DSP layout from save state version 1 (2127 and earlier), used only for
 * read-only migration. Field types and serialization order must match the original layout.
 */
namespace AudioCore::HLE::Legacy {

using Format = SourceConfiguration::Configuration::Format;
using MonoOrStereo = SourceConfiguration::Configuration::MonoOrStereo;
using InterpolationMode = SourceConfiguration::Configuration::InterpolationMode;
using OutputFormat = DspConfiguration::OutputFormat;

struct Buffer {
    PAddr physical_address{};
    u32 length{};
    u8 adpcm_ps{};
    std::array<u16, 2> adpcm_yn{};
    bool adpcm_dirty{};
    bool is_looping{};
    u16 buffer_id{};
    MonoOrStereo mono_or_stereo{};
    Format format{};
    bool from_queue{};
    u32 play_position{};
    bool has_played{};

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & physical_address;
        ar & length;
        ar & adpcm_ps;
        ar & adpcm_yn;
        ar & adpcm_dirty;
        ar & is_looping;
        ar & buffer_id;
        ar & mono_or_stereo;
        ar & format;
        ar & from_queue;
        ar & play_position;
        ar & has_played;
    }
};

struct BufferOrder {
    bool operator()(const Buffer& a, const Buffer& b) const {
        return a.buffer_id > b.buffer_id;
    }
};

struct SourceState {
    bool enabled{};
    u16 sync_count{};
    std::array<std::array<float, 4>, 3> gain{};
    std::array<std::array<float, 4>, 3> gain_ramp_start{};
    std::array<bool, 3> gain_ramp_active{};
    std::priority_queue<Buffer, std::vector<Buffer>, BufferOrder> input_queue;
    MonoOrStereo mono_or_stereo{};
    Format format{};
    u32 current_sample_number{};
    PAddr current_buffer_physical_address{};
    u32 current_buffer_length{};
    MonoOrStereo current_buffer_mono_or_stereo{};
    Format current_buffer_format{};
    bool current_buffer_is_looping{};
    std::deque<std::array<s16, 2>> current_buffer;
    bool buffer_update{};
    u16 current_buffer_id{};
    std::array<s16, 16> adpcm_coeffs{};
    float rate_multiplier{};
    InterpolationMode interpolation_mode{};

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & enabled;
        ar & sync_count;
        ar & gain;
        ar & gain_ramp_start;
        ar & gain_ramp_active;
        ar & input_queue;
        ar & mono_or_stereo;
        ar & format;
        ar & current_sample_number;
        ar & current_buffer_physical_address;
        ar & current_buffer_length;
        ar & current_buffer_mono_or_stereo;
        ar & current_buffer_format;
        ar & current_buffer_is_looping;
        ar & current_buffer;
        ar & buffer_update;
        ar & current_buffer_id;
        ar & adpcm_coeffs;
        ar & rate_multiplier;
        ar & interpolation_mode;
    }
};

struct Source {
    SourceState state;
    SourceState backup_state;
    StereoFrame16 current_frame{};
    StereoFrame16 backup_frame{};

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & state;
        ar & backup_state;
        ar & current_frame;
        ar & backup_frame;
    }
};

struct DelayEffect {
    bool enabled{};
    u32 delay_samples{};
    float g{};
    float a{};
    float b{};
    std::array<std::vector<float>, 4> delay_output{};
    std::array<float, 4> last_output{};
    std::size_t delay_pos{};

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & enabled;
        ar & delay_samples;
        ar & g;
        ar & a;
        ar & b;
        ar & delay_output;
        ar & last_output;
        ar & delay_pos;
    }
};

struct ReverbEffect {
    template <class Archive>
    void serialize(Archive&, const unsigned int) {}
};

struct MixerState {
    std::array<float, 3> intermediate_mixer_volume{};
    std::array<bool, 2> aux_bus_enable{};
    std::array<QuadFrame32, 3> intermediate_mix_buffer{};
    std::array<DelayEffect, 2> delay_effect{};
    std::array<ReverbEffect, 2> reverb_effect{};
    OutputFormat output_format{};

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & intermediate_mixer_volume;
        ar & aux_bus_enable;
        ar & intermediate_mix_buffer;
        ar & delay_effect;
        ar & reverb_effect;
        ar & output_format;
    }
};

struct Mixers {
    StereoFrame16 current_frame{};
    StereoFrame16 backup_frame{};
    MixerState state;
    MixerState backup_state;

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & current_frame;
        ar & backup_frame;
        ar & state;
        ar & backup_state;
    }
};

/// Matches the fields serialized directly by DspHle::Impl in v1 states.
struct Dsp {
    DspMemory backup_dsp_memory;
    DspState dsp_state{};
    std::array<std::vector<u8>, num_dsp_pipe> pipe_data{};
    bool sleep_pending{};
    u32 sleep_reply_frames{};
    std::array<Source, num_sources> sources{};
    Mixers mixers;

    template <class Archive>
    void Load(Archive& ar) {
        ar& boost::serialization::make_binary_object(backup_dsp_memory.raw_memory.data(),
                                                     backup_dsp_memory.raw_memory.size());
        // Firmware leaves unused_0 zeroed; non-zero bytes indicate a post-rework v1 state
        // whose layout doesn't match, so fail before reading container lengths.
        const auto& unused = backup_dsp_memory.unused_0;
        if (std::any_of(std::begin(unused), std::end(unused),
                        [](u8 value) { return value != 0; })) {
            throw std::runtime_error("Save state has an HLE DSP state of an unknown layout");
        }
        ar & dsp_state;
        ar & pipe_data;
        ar & sleep_pending;
        ar & sleep_reply_frames;
        ar & sources;
        ar & mixers;
    }
};

} // namespace AudioCore::HLE::Legacy
