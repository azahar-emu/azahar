// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <boost/serialization/array.hpp>
#include "audio_core/audio_types.h"
#include "audio_core/hle/effects.h"
#include "audio_core/hle/shared_memory.h"

namespace AudioCore::HLE {

class Mixers final {
public:
    Mixers() {
        Reset();
    }

    void Reset();

    void Sleep();
    void Wakeup();

    /// The aux returns are read from aux_samples and then replaced by the aux sends.
    DspStatus Tick(DspConfiguration& config, IntermediateMixSamples& aux_samples,
                   const std::array<QuadFrame32, 3>& input);

    StereoFrame16 GetOutput() const {
        return current_frame;
    }

private:
    StereoFrame16 current_frame = {};
    StereoFrame16 backup_frame = {}; // TODO(PabloMK7): Check if we actually need this

    using OutputFormat = DspConfiguration::OutputFormat;

    struct MixerState {
        float master_volume = 0.0f;
        /// Unsigned Q15
        std::array<u16, 2> aux_return_volume = {};

        std::array<bool, 2> aux_bus_enable = {};
        std::array<QuadFrame32, 3> intermediate_mix_buffer = {};

        // Effect index i applies to intermediate_mix_buffer[i + 1].
        std::array<DelayEffect, 2> delay_effect = {};
        std::array<ReverbEffect, 2> reverb_effect = {};

        OutputFormat output_format = OutputFormat::Stereo;

        template <class Archive>
        void serialize(Archive& ar, const unsigned int) {
            ar & master_volume;
            ar & aux_return_volume;
            ar & aux_bus_enable;
            ar & intermediate_mix_buffer;
            ar & delay_effect;
            ar & reverb_effect;
            ar & output_format;
        }
    };

    MixerState state;
    MixerState backup_state;

    /// INTERNAL: Update our internal state based on the current config.
    void ParseConfig(DspConfiguration& config);
    /// INTERNAL: Fill the buffer of an aux bus and exchange its samples with the ARM11.
    void ProcessAuxBus(std::size_t bus, IntermediateMixSamples::Samples& aux_samples,
                       const QuadFrame32& input);
    /// INTERNAL: Whether an aux bus is on or has an effect enabled.
    bool IsBusActive(std::size_t bus) const;
    /// INTERNAL: Mix current_frame.
    void MixCurrentFrame();
    /// INTERNAL: Downmix from quadraphonic to stereo based on status.output_format and accumulate
    /// into current_frame.
    void DownmixAndMixIntoCurrentFrame(float gain, const QuadFrame32& samples);
    /// INTERNAL: Generate DspStatus based on internal state.
    DspStatus GetCurrentStatus() const;

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & current_frame;
        ar & backup_frame;
        ar & state;
        ar & backup_state;
    }
    friend class boost::serialization::access;
};

} // namespace AudioCore::HLE
