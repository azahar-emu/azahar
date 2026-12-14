// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <boost/serialization/array.hpp>
#include "audio_core/audio_types.h"
#include "audio_core/hle/common.h"
#include "audio_core/hle/effects.h"
#include "audio_core/hle/shared_memory.h"
#include "audio_core/hle/surround.h"

namespace AudioCore::HLE {

namespace Legacy {
struct Mixers;
}

class Mixers final {
public:
    Mixers() {
        Reset();
    }

    void Reset();

    void SetSurroundFilters(const Surround::Filters& filters) {
        surround_filters = filters;
    }

    /// Writes the state the firmware keeps across a sleep.
    void SaveSleepState(DspSleepState& sleep_state) const;
    /// Resets the mixer and rebuilds it from the state the application restored for the wakeup.
    void RestoreSleepState(const DspSleepState& sleep_state);

    /// Populates mixer state from a v1 save state (expects surround filters to be set first).
    void LoadLegacyState(const Legacy::Mixers& legacy);
    /// Restores mixer settings missing from v1 save states using the two DSP shared-memory
    /// regions.
    void FinishLegacyLoad(const SharedMemory& newer, const SharedMemory& older);

    /// The aux returns are read from aux_samples and then replaced by the aux sends. The
    /// configuration is read from region, which the surround settings may also write to.
    DspStatus Tick(SharedMemory& region, IntermediateMixSamples& aux_samples,
                   const IntermediateMixes& input);

    StereoFrame16 GetOutput() const {
        return current_frame;
    }

private:
    StereoFrame16 current_frame = {};

    using OutputFormat = DspConfiguration::OutputFormat;

    struct MixerState {
        /// Unsigned Q15
        u16 master_volume = 0;
        std::array<u16, 2> aux_return_volume = {};

        std::array<bool, 2> aux_bus_enable = {};
        std::array<bool, 2> aux_front_bypass = {};
        std::array<QuadFrame32, 3> intermediate_mix_buffer = {};

        // Effect index i applies to intermediate_mix_buffer[i + 1].
        std::array<DelayEffect, 2> delay_effect = {};
        std::array<ReverbEffect, 2> reverb_effect = {};

        OutputFormat output_format = OutputFormat::Stereo;
        /// Signed Q15, 0x8000 is +1.0
        s32 rear_ratio = 0;
        bool soft_clip = false;

        /// The last headphones_connected value, which the surround compares against.
        u16 headphones_connected = 0;
        Surround surround;

        template <class Archive>
        void serialize(Archive& ar, const unsigned int) {
            ar & master_volume;
            ar & aux_return_volume;
            ar & aux_bus_enable;
            ar & aux_front_bypass;
            ar & intermediate_mix_buffer;
            ar & delay_effect;
            ar & reverb_effect;
            ar & output_format;
            ar & rear_ratio;
            ar & soft_clip;
            ar & headphones_connected;
            ar & surround;
        }
    };

    MixerState state;
    Surround::Filters surround_filters{};

    /// INTERNAL: Update our internal state based on the current config.
    void ParseConfig(SharedMemory& region);
    /// INTERNAL: Update the surruond settings.
    void ParseSurroundConfig(SharedMemory& region);
    /// INTERNAL: Fill the buffer of an aux bus and exchange its samples with the ARM11.
    void ProcessAuxBus(std::size_t bus, IntermediateMixSamples::Samples& aux_samples,
                       const QuadFrame32& input);
    /// INTERNAL: Whether an aux bus is on or has an effect enabled.
    bool IsBusActive(std::size_t bus) const;
    /// INTERNAL: Mix current_frame.
    void MixCurrentFrame(const IntermediateMixes& input);
    /// INTERNAL: Generate DspStatus based on internal state.
    DspStatus GetCurrentStatus() const;

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & current_frame;
        ar & state;
        ar & surround_filters;
    }
    friend class boost::serialization::access;
};

} // namespace AudioCore::HLE
