// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <cstring>
#include <span>
#include "audio_core/hle/common.h"
#include "audio_core/hle/surround.h"
#include "audio_core/hle/surround_tables.h"

namespace AudioCore::HLE {

namespace {

constexpr s16 default_depth = 0x7FFF;

/**
 * Adds floor(h[k] * x[n - k] / 2^15) to out[n] for every tap, newest sample first. As the firmware
 * does, the sum saturates to 32 bits after each tap. buffer holds taps - 1 older samples, then the
 * frame.
 */
template <std::size_t taps>
void Fir(std::array<s32, samples_per_frame>& out, std::span<const s32> buffer,
         const std::array<s16, taps>& h) {
    constexpr std::size_t history = taps - 1;
    const s64 bound = AbsMax(out) + ((AbsMax(buffer) * AbsSum(h)) >> 15) + taps;
    if (bound <= 0x7FFFFFFF) {
        // floor(h * x / 2^15) is 2 * h * x_high + floor(h * x_low / 2^15), the products fit in
        // 32 bits. The sum is exact modulo 2^32 and in range, so it can be computed in 32 bits.
        std::array<s32, history + samples_per_frame> high;
        std::array<s32, history + samples_per_frame> low;
        for (std::size_t i = 0; i < high.size(); i++) {
            high[i] = buffer[i] >> 16;
            low[i] = buffer[i] & 0xFFFF;
        }
        std::array<u32, samples_per_frame> sum;
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            sum[n] = static_cast<u32>(out[n]);
        }
        static_assert(taps % 2 == 0);
        for (std::size_t k = 0; k < taps; k += 2) {
            const s32 h0 = h[k];
            const s32 h1 = h[k + 1];
            if (h0 == 0 && h1 == 0) {
                continue;
            }
            const s32* x0_high = &high[history - k];
            const s32* x0_low = &low[history - k];
            const s32* x1_high = x0_high - 1;
            const s32* x1_low = x0_low - 1;
            for (std::size_t n = 0; n < samples_per_frame; n++) {
                sum[n] +=
                    2 * (static_cast<u32>(h0 * x0_high[n]) + static_cast<u32>(h1 * x1_high[n])) +
                    static_cast<u32>((h0 * x0_low[n]) >> 15) +
                    static_cast<u32>((h1 * x1_low[n]) >> 15);
            }
        }
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            out[n] = static_cast<s32>(sum[n]);
        }
        return;
    }
    for (std::size_t n = 0; n < samples_per_frame; n++) {
        const s32* x = &buffer[history + n];
        s64 sum = out[n];
        for (std::size_t k = 0; k < taps; k++) {
            sum = Saturate32(sum +
                             ((static_cast<s64>(h[k]) * x[-static_cast<std::ptrdiff_t>(k)]) >> 15));
        }
        out[n] = static_cast<s32>(sum);
    }
}

/// Builds the input of a FIR from its history and the frame, and keeps the newest samples.
template <std::size_t history_size>
std::array<s32, history_size + samples_per_frame> FirInput(
    std::span<s32, history_size> history, const std::array<s32, samples_per_frame>& frame) {
    std::array<s32, history_size + samples_per_frame> buffer;
    std::copy(history.begin(), history.end(), buffer.begin());
    std::copy(frame.begin(), frame.end(), buffer.begin() + history_size);
    std::copy(buffer.end() - history_size, buffer.end(), history.begin());
    return buffer;
}

// The firmware multiplies a Q30 coefficient by a 32-bit sample from three 16-bit partial products
// and leaves out the product of the two low halves.
s64 IirProduct(s32 coefficient, s32 sample) {
    const s64 coefficient_high = coefficient >> 16;
    const s64 coefficient_low = coefficient & 0xFFFF;
    const s64 sample_high = sample >> 16;
    const s64 sample_low = sample & 0xFFFF;
    return 2 * coefficient_high * sample_high + ((2 * coefficient_high * sample_low) >> 16) +
           ((2 * coefficient_low * sample_high) >> 16);
}

void Iir(std::array<s32, samples_per_frame>& samples, std::array<s32, 4>& state,
         const std::array<s32, 5>& coefficients) {
    auto& [x1, x2, y1, y2] = state;
    for (s32& sample : samples) {
        const s32 x0 = sample;
        const s64 sum = IirProduct(coefficients[0], x0) + IirProduct(coefficients[1], x1) +
                        IirProduct(coefficients[2], x2) + IirProduct(coefficients[3], y1) +
                        IirProduct(coefficients[4], y2);
        const s32 y0 = Saturate32(2 * sum);
        x2 = x1;
        x1 = x0;
        y2 = y1;
        y1 = y0;
        sample = y0;
    }
}

s32 ReadIir(const std::array<u8, 0x214>& filters, std::size_t index) {
    u32 value;
    std::memcpy(&value, &filters[0x200 + index * 4], sizeof(value));
    return static_cast<s32>(value);
}

} // Anonymous namespace

void Surround::Reset(const Filters& filters) {
    headphones = false;
    depth = default_depth;
    iir_enable = true;
    speaker_fir = SpeakerFirPosition0;
    headphone_fir = HeadphoneFirPosition0;
    headphone_iir = HeadphoneIir;

    // The firmware keeps its own special filter when the calibration has none, but always takes
    // the calibration's IIR coefficients.
    std::array<s16, 2 * special_taps> special = DefaultSpecialFilter;
    if (std::any_of(filters.begin(), filters.begin() + 0x200,
                    [](u8 value) { return value != 0; })) {
        std::memcpy(special.data(), filters.data(), sizeof(special));
    }
    std::copy_n(special.begin(), special_taps, special_direct.begin());
    std::copy_n(special.begin() + special_taps, special_taps, special_cross.begin());
    for (std::size_t i = 0; i < speaker_iir.size(); i++) {
        speaker_iir[i] = ReadIir(filters, i);
    }

    ClearHistory();
}

void Surround::ClearHistory() {
    for (auto& history : fir_history) {
        history.fill(0);
    }
    for (auto& history : special_history) {
        history.fill(0);
    }
    for (auto& state : iir_state) {
        state.fill(0);
    }
}

void Surround::SetHeadphones(bool headphones_) {
    headphones = headphones_;
    ClearHistory();
}

void Surround::SetDepth(u16 depth_) {
    depth = static_cast<s16>(depth_);
}

void Surround::SetIirEnable(bool enable) {
    iir_enable = enable;
}

bool Surround::LoadSpeakerPosition(u16 position, SurroundFirTables<surround_speaker_taps>& speaker,
                                   SurroundFirTables<surround_headphone_taps>& headphone) {
    if (position > 1) {
        return false;
    }
    const SpeakerTables& speaker_tables = position == 1 ? SpeakerFirPosition1 : SpeakerFirPosition0;
    const HeadphoneTables& headphone_tables =
        position == 1 ? HeadphoneFirPosition1 : HeadphoneFirPosition0;
    for (std::size_t i = 0; i < 4; i++) {
        std::copy(speaker_tables[i].begin(), speaker_tables[i].end(), speaker.tables[i].begin());
        std::copy(headphone_tables[i].begin(), headphone_tables[i].end(),
                  headphone.tables[i].begin());
    }
    SetSpeakerFir(speaker);
    SetHeadphoneFir(headphone);
    return true;
}

void Surround::SetSpecialFilter(const SurroundSpecialFilter& filter) {
    std::copy_n(filter.coefficients.begin(), special_taps, special_direct.begin());
    std::copy_n(filter.coefficients.begin() + special_taps, special_taps, special_cross.begin());
}

void Surround::SetSpeakerFir(const SurroundFirTables<surround_speaker_taps>& tables) {
    for (std::size_t i = 0; i < 4; i++) {
        std::copy(tables.tables[i].begin(), tables.tables[i].end(), speaker_fir[i].begin());
    }
}

void Surround::SetHeadphoneFir(const SurroundFirTables<surround_headphone_taps>& tables) {
    for (std::size_t i = 0; i < 4; i++) {
        std::copy(tables.tables[i].begin(), tables.tables[i].end(), headphone_fir[i].begin());
    }
}

void Surround::SetSpeakerIir(const SurroundIir& iir) {
    for (std::size_t i = 0; i < speaker_iir.size(); i++) {
        speaker_iir[i] = static_cast<s32>(static_cast<u32>(iir.coefficients[i]));
    }
}

void Surround::SetHeadphoneIir(const SurroundIir& iir) {
    for (std::size_t i = 0; i < headphone_iir.size(); i++) {
        headphone_iir[i] = static_cast<s32>(static_cast<u32>(iir.coefficients[i]));
    }
}

void Surround::Process(const QuadFrame32& input, const StereoFrame32& surround_front,
                       StereoFrame32& output) {
    using Channel = std::array<s32, samples_per_frame>;
    std::array<Channel, 2> out{};

    // Each channel reaches both outputs through two of the four tables, the front channels
    // through tables 0 and 1 and the rear ones through tables 2 and 3.
    static constexpr std::array<std::array<std::size_t, 2>, 4> table_of_output{{
        {1, 0},
        {0, 1},
        {3, 2},
        {2, 3},
    }};
    for (std::size_t channel = 0; channel < 4; channel++) {
        Channel x;
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            x[n] = Wrap32(static_cast<s64>(input[n][channel]) << 8);
        }
        // The history keeps the inputs of the longer filters, the newest last.
        auto& history = fir_history[channel];
        if (headphones) {
            const auto buffer = FirInput(std::span(history), x);
            for (std::size_t o = 0; o < 2; o++) {
                Fir(out[o], buffer, headphone_fir[table_of_output[channel][o]]);
            }
        } else {
            constexpr std::size_t size = surround_speaker_taps - 1;
            const auto buffer =
                FirInput(std::span<s32, size>(history.data() + history.size() - size, size), x);
            for (std::size_t o = 0; o < 2; o++) {
                Fir(out[o], buffer, speaker_fir[table_of_output[channel][o]]);
            }
        }
    }

    const auto add_front = [&] {
        for (std::size_t o = 0; o < 2; o++) {
            for (std::size_t n = 0; n < samples_per_frame; n++) {
                const s32 front = Wrap32(static_cast<s64>(surround_front[n][o]) << 7);
                out[o][n] = Saturate32(static_cast<s64>(out[o][n]) + front);
            }
        }
    };

    if (!headphones) {
        add_front();
    }
    if (iir_enable) {
        for (std::size_t o = 0; o < 2; o++) {
            Iir(out[o], iir_state[o], headphones ? headphone_iir : speaker_iir);
        }
    }
    if (headphones) {
        add_front();
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            for (std::size_t o = 0; o < 2; o++) {
                output[n][o] = out[o][n] >> 7;
            }
        }
        return;
    }

    // For speakers, each output also reaches the other side through the cross filter, scaled
    // by the depth.
    std::array<Channel, 2> direct{};
    std::array<Channel, 2> cross{};
    for (std::size_t o = 0; o < 2; o++) {
        const auto buffer = FirInput(std::span(special_history[o]), out[o]);
        Fir(direct[o], buffer, special_direct);
        Fir(cross[o], buffer, special_cross);
        for (s32& sample : cross[o]) {
            sample = Saturate32(MulQ15(sample, depth));
        }
    }
    for (std::size_t n = 0; n < samples_per_frame; n++) {
        for (std::size_t o = 0; o < 2; o++) {
            output[n][o] = Saturate32(static_cast<s64>(direct[o][n]) + cross[o ^ 1][n]) >> 7;
        }
    }
}

} // namespace AudioCore::HLE
