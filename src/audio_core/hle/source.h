// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <boost/serialization/array.hpp>
#include "audio_core/audio_types.h"
#include "audio_core/codec.h"
#include "audio_core/hle/common.h"
#include "audio_core/hle/filter.h"
#include "audio_core/interpolate.h"
#include "common/common_types.h"

namespace Memory {
class MemorySystem;
}

namespace AudioCore::HLE {

namespace Legacy {
struct Source;
}

/**
 * This module performs:
 * - Buffer management
 * - Decoding of buffers
 * - Buffer resampling and interpolation
 * - Per-source filtering (SimpleFilter, BiquadFilter)
 * - Per-source gain
 * - Other per-source processing
 */
class Source final {
public:
    explicit Source(std::size_t source_id_) : source_id(source_id_) {
        Reset();
    }

    /// Resets internal state.
    void Reset();

    /// Writes the state the firmware keeps across a sleep.
    void SaveSleepState(SourceSleepRecord& record) const;
    /// Resets the source and rebuilds it from the state the application restored for the wakeup.
    void RestoreSleepState(const SourceSleepRecord& record, const SourceStatus::Status& status);

    /// Sets the memory system to read data from
    void SetMemory(Memory::MemorySystem& memory);

    /// Populates source state from a v1 save state.
    void LoadLegacyState(const Legacy::Source& legacy);
    /// Restores queued buffer slots and source settings missing from v1 save states using
    /// the two DSP shared-memory regions.
    void FinishLegacyLoad(const SourceConfiguration::Configuration& newer,
                          const SourceConfiguration::Configuration& older);

    /**
     * This is called once every audio frame. This performs per-source processing every frame.
     * As the DSP firmware does, the frame is generated and mixed with the current state before
     * the new configuration is applied.
     * @param config The new configuration we've got for this Source from the application.
     * @param adpcm_coeffs ADPCM coefficients to use if config tells us to use them (may contain
     * invalid values otherwise).
     * @param intermediate_mixes The intermediate mixes to mix this source's output into.
     * @return The current status of this Source. This is given back to the emulated application via
     * SharedMemory.
     */
    SourceStatus::Status Tick(SourceConfiguration::Configuration& config,
                              const s16_le (&adpcm_coeffs)[16],
                              IntermediateMixes& intermediate_mixes);

private:
    const std::size_t source_id;
    Memory::MemorySystem* memory_system{};
    StereoFrame16 current_frame;

    using Format = SourceConfiguration::Configuration::Format;
    using InterpolationMode = SourceConfiguration::Configuration::InterpolationMode;
    using MonoOrStereo = SourceConfiguration::Configuration::MonoOrStereo;

    /// Internal representation of a buffer for our buffer queue
    struct Buffer {
        PAddr physical_address = 0;
        u32 length = 0;
        std::array<u16, 2> adpcm_yn = {};
        bool adpcm_dirty = false;
        bool is_looping = false;
        u16 buffer_id = 0;
        u32 play_position = 0; ///< Starting sample, for the embedded buffer
        bool has_play_position = false;

    private:
        template <class Archive>
        void serialize(Archive& ar, const unsigned int) {
            ar & physical_address;
            ar & length;
            ar & adpcm_yn;
            ar & adpcm_dirty;
            ar & is_looping;
            ar & buffer_id;
            ar & play_position;
            ar & has_play_position;
        }
        friend class boost::serialization::access;
    };

    struct SourceState {

        // State variables

        bool enabled = false;
        u16 sync_count = 0;

        // Mixing

        /// Gains in unsigned Q15, as configured and as last played.
        std::array<std::array<u16, 4>, 3> gain = {};
        std::array<std::array<u16, 4>, 3> played_gain = {};
        bool fade_in = false;
        /// The front channels of mix 0 skip the surround processing.
        bool front_bypass = false;
        /// Only the front channels of mix 0 play, running the surround processing after the
        /// panning filters.
        bool surround_front = false;

        // Buffer queue

        Buffer embedded_buffer = {};
        bool embedded_buffer_pending = false;

        std::array<Buffer, 4> queue = {};
        u16 queue_mask = 0;
        u8 queue_filled = 0;
        u8 queue_next = 0;
        MonoOrStereo mono_or_stereo = MonoOrStereo::Mono;
        Format format = Format::ADPCM;

        // Current buffer

        u32 current_sample_number = 0;
        PAddr current_buffer_physical_address = 0;
        u32 current_buffer_length = 0;
        bool current_buffer_is_looping = false;
        bool current_buffer_from_queue = false;
        bool current_buffer_adpcm_dirty = false;
        std::array<u16, 2> current_buffer_adpcm_yn = {};
        AudioInterp::SampleQueue current_buffer;
        /// Samples at the front of current_buffer that belong to the previous buffer.
        u32 carried_samples = 0;
        /// Whether a frame has been generated since the current buffer started.
        bool current_buffer_played = false;

        // buffer_id state

        bool buffer_update = false;
        u16 last_buffer_id = 0;
        u16 current_buffer_id = 0;

        // Decoding state

        std::array<s16, 16> adpcm_coeffs = {};
        Codec::ADPCMState adpcm_state = {};

        // Resampling state

        u32 rate_step = 1 << 24;
        InterpolationMode interpolation_mode = InterpolationMode::Polyphase;
        u8 polyphase_table = 0;
        AudioInterp::State interp_state = {};

        // Filter state

        SourceFilters filters = {};

    private:
        template <class Archive>
        void serialize(Archive& ar, const unsigned int) {
            ar & enabled;
            ar & sync_count;
            ar & gain;
            ar & played_gain;
            ar & fade_in;
            ar & front_bypass;
            ar & surround_front;
            ar & embedded_buffer;
            ar & embedded_buffer_pending;
            ar & queue;
            ar & queue_mask;
            ar & queue_filled;
            ar & queue_next;
            ar & mono_or_stereo;
            ar & format;
            ar & current_sample_number;
            ar & current_buffer_physical_address;
            ar & current_buffer_length;
            ar & current_buffer_is_looping;
            ar & current_buffer_from_queue;
            ar & current_buffer_adpcm_dirty;
            ar & current_buffer_adpcm_yn;
            ar & current_buffer;
            ar & carried_samples;
            ar & current_buffer_played;
            ar & buffer_update;
            ar & last_buffer_id;
            ar & current_buffer_id;
            ar & adpcm_coeffs;
            ar & adpcm_state.yn1;
            ar & adpcm_state.yn2;
            ar & rate_step;
            ar & interpolation_mode;
            ar & polyphase_table;
            ar & interp_state.xn1;
            ar & interp_state.xn2;
            ar & interp_state.xn3;
            ar & interp_state.fposition;
        }
        friend class boost::serialization::access;
    };

    SourceState state;

    // Internal functions

    /// INTERNAL: Update our internal state based on the current config.
    void ParseConfig(SourceConfiguration::Configuration& config, const s16_le (&adpcm_coeffs)[16]);
    /// INTERNAL: Generate the current audio output for this frame based on our internal state.
    void GenerateFrame();
    /// INTERNAL: Mix this source's output into the intermediate mixes, using the gains for the
    /// `intermediate_mix_id` intermediate mixer.
    void MixInto(IntermediateMixes& mixes, std::size_t intermediate_mix_id);
    /// INTERNAL: Add this source's output to dest, ramping from played_gains to gains when they
    /// differ.
    void MixGains(QuadFrame32& dest, const std::array<u16, 4>& gains,
                  const std::array<u16, 4>& played_gains) const;
    /// INTERNAL: Starts a new embedded buffer, or the next queued buffer when the current one has
    /// ended, or ends the source.
    void AdvanceBuffers();
    /// INTERNAL: Makes the pending embedded buffer, or else the next queued buffer, the current
    /// buffer. Returns false when there is none.
    bool DequeueBuffer();
    /// INTERNAL: Resamples current_buffer into current_frame from frame_position on.
    void Interpolate(std::size_t& frame_position);
    /// INTERNAL: Plays the end of the stream after its last buffer.
    void PlayStreamEnd(std::size_t& frame_position);
    /// INTERNAL: Whether every sample of the current buffer has been consumed.
    bool CurrentBufferFinished() const;
    /// INTERNAL: Number of samples of the current buffer not consumed yet.
    u32 RemainingSamples() const;
    /// INTERNAL: Starts the next pass of a looping current buffer.
    void RestartLoop();
    /// INTERNAL: Copies the ADPCM decoder history into the interpolator history.
    void LoadAdpcmHistory();
    /// INTERNAL: Writes the ADPCM history the next buffer or pass starts from over the last two
    /// samples of the current buffer, once they are read.
    void LoadNextAdpcmHistoryEarly();
    /// INTERNAL: Clears the interpolator history. Returns whether it left a silent sample at the
    /// front of current_buffer.
    bool ClearInterpolatorHistory();
    /// INTERNAL: Reads samples of the current buffer from memory until current_buffer holds
    /// `needed` samples or reaches the end of the buffer.
    void ReadSamples(std::size_t needed);
    /// INTERNAL: Generates a SourceStatus::Status based on our internal state.
    SourceStatus::Status GetCurrentStatus();

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & state;
        ar & current_frame;
    }
    friend class boost::serialization::access;
};

} // namespace AudioCore::HLE
