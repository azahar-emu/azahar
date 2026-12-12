// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <boost/serialization/array.hpp>
#include "audio_core/audio_types.h"
#include "audio_core/hle/shared_memory.h"
#include "common/common_types.h"

namespace AudioCore::HLE {

/**
 * The surround output mode of the DSP firmware. The four channels pass through FIR filters that
 * place them around the listener, then through an IIR filter. For speakers, a special filter from
 * the console's 3D filters calibration adds a crossed path whose level is the surround depth.
 */
class Surround final {
public:
    /// Config block 0x70000, with u16 SpecialFilter[0x100] and u32 IIRSurroundFilter[5].
    using Filters = std::array<u8, 0x214>;

    /// Sets the state the firmware starts with, with the 3D filters it was loaded with.
    void Reset(const Filters& filters);

    void SetHeadphones(bool headphones);
    void SetDepth(u16 depth);
    void SetIirEnable(bool enable);
    u16 GetDepth() const {
        return static_cast<u16>(depth);
    }
    bool GetIirEnable() const {
        return iir_enable;
    }
    /// Loads the firmware's tables of a speaker position into the application's structures.
    /// Returns false for an unknown position, which changes nothing.
    bool LoadSpeakerPosition(u16 position, SurroundFirTables<surround_speaker_taps>& speaker,
                             SurroundFirTables<surround_headphone_taps>& headphone);
    void SetSpecialFilter(const SurroundSpecialFilter& filter);
    void SetSpeakerFir(const SurroundFirTables<surround_speaker_taps>& tables);
    void SetHeadphoneFir(const SurroundFirTables<surround_headphone_taps>& tables);
    void SetSpeakerIir(const SurroundIir& iir);
    void SetHeadphoneIir(const SurroundIir& iir);

    /// Mixes the four channels down to two. surround_front is added after the panning filters.
    void Process(const QuadFrame32& input, const StereoFrame32& surround_front,
                 StereoFrame32& output);

    static constexpr std::size_t special_taps = 0x7C;

private:
    using IirCoefficients = std::array<s32, 5>;

    bool headphones = false;
    s16 depth = 0;
    bool iir_enable = false;

    std::array<std::array<s16, surround_speaker_taps>, 4> speaker_fir{};
    std::array<std::array<s16, surround_headphone_taps>, 4> headphone_fir{};
    std::array<s16, special_taps> special_direct{};
    std::array<s16, special_taps> special_cross{};
    IirCoefficients speaker_iir{};
    IirCoefficients headphone_iir{};

    /// The last inputs of each filter, oldest first.
    std::array<std::array<s32, surround_headphone_taps - 1>, 4> fir_history{};
    std::array<std::array<s32, special_taps - 1>, 2> special_history{};
    /// x[n-1], x[n-2], y[n-1], y[n-2] of each output.
    std::array<std::array<s32, 4>, 2> iir_state{};

    void ClearHistory();

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        ar & headphones;
        ar & depth;
        ar & iir_enable;
        ar & speaker_fir;
        ar & headphone_fir;
        ar & special_direct;
        ar & special_cross;
        ar & speaker_iir;
        ar & headphone_iir;
        ar & fir_history;
        ar & special_history;
        ar & iir_state;
    }
    friend class boost::serialization::access;
};

} // namespace AudioCore::HLE
