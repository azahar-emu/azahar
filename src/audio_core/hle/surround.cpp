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

/// Builds the input of a FIR from its history and the frame, and keeps the newest samples.
template <std::size_t history_size>
std::array<s32, history_size + samples_per_frame> FirBuffer(
    std::span<s32, history_size> history, const std::array<s32, samples_per_frame>& frame) {
    std::array<s32, history_size + samples_per_frame> buffer;
    std::copy(history.begin(), history.end(), buffer.begin());
    std::copy(frame.begin(), frame.end(), buffer.begin() + history_size);
    std::copy(buffer.end() - history_size, buffer.end(), history.begin());
    return buffer;
}

/**
 * The input of FIRs, the older samples then the frame. floor(h * x / 2^15) is
 * 2 * h * x_high + floor(h * x_low / 2^15), and these products fit in 32 bits, so the halves are
 * split once for every FIR of the input.
 */
template <std::size_t size>
class FirInput {
public:
    explicit FirInput(const std::array<s32, size>& samples_)
        : samples(samples_), abs_max(AbsMax(samples_)) {
        for (std::size_t i = 0; i < size; i++) {
            high[i] = samples[i] >> 16;
            low[i] = samples[i] & 0xFFFF;
        }
    }

    const std::array<s32, size>& samples;
    const s64 abs_max;
    std::array<s32, size> high;
    std::array<s32, size> low;
};

/**
 * Whether the partial sum of a FIR fit the 32-bit range. The firmware saturates the sum after
 * each tap, and when no partial sum leaves the range, the sum is exact modulo 2^32 and can be
 * computed in 32 bits in any order.
 */
template <std::size_t taps, std::size_t size>
bool FirFitsIn32(const std::array<s32, samples_per_frame>& out, const FirInput<size>& x,
                 const std::array<s16, taps>& h) {
    return AbsMax(out) + ((x.abs_max * AbsSum(h)) >> 15) + static_cast<s64>(taps) <= 0x7FFFFFFF;
}

/**
 * Adds floor(h[k] * x[n - k] / 2^15) to out[n] for every tap, newest sample first. As the firmware
 * does, the sum saturates to 32 bits after each tap. The input holds taps - 1 older samples, then
 * the frame.
 */
template <std::size_t taps, std::size_t size>
void Fir(std::array<s32, samples_per_frame>& out, const FirInput<size>& x,
         const std::array<s16, taps>& h) {
    constexpr std::size_t history = taps - 1;
    static_assert(size == history + samples_per_frame);
    if (x.abs_max == 0) {
        return;
    }
    if (!FirFitsIn32(out, x, h)) {
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            const s32* sample = &x.samples[history + n];
            s64 sum = out[n];
            for (std::size_t k = 0; k < taps; k++) {
                sum = Saturate32(
                    sum +
                    ((static_cast<s64>(h[k]) * sample[-static_cast<std::ptrdiff_t>(k)]) >> 15));
            }
            out[n] = static_cast<s32>(sum);
        }
        return;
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
        const s32* x0_high = &x.high[history - k];
        const s32* x0_low = &x.low[history - k];
        const s32* x1_high = x0_high - 1;
        const s32* x1_low = x0_low - 1;
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            sum[n] += 2 * (static_cast<u32>(h0 * x0_high[n]) + static_cast<u32>(h1 * x1_high[n])) +
                      static_cast<u32>((h0 * x0_low[n]) >> 15) +
                      static_cast<u32>((h1 * x1_low[n]) >> 15);
        }
    }
    for (std::size_t n = 0; n < samples_per_frame; n++) {
        out[n] = static_cast<s32>(sum[n]);
    }
}

/// Two FIRs of the same input, in one pass when both fit in 32 bits.
template <std::size_t taps, std::size_t size>
void Fir(std::array<s32, samples_per_frame>& out_a, const std::array<s16, taps>& h_a,
         std::array<s32, samples_per_frame>& out_b, const std::array<s16, taps>& h_b,
         const FirInput<size>& x) {
    constexpr std::size_t history = taps - 1;
    static_assert(size == history + samples_per_frame);
    if (x.abs_max == 0) {
        return;
    }
    if (!FirFitsIn32(out_a, x, h_a) || !FirFitsIn32(out_b, x, h_b)) {
        Fir(out_a, x, h_a);
        Fir(out_b, x, h_b);
        return;
    }
    std::array<u32, samples_per_frame> sum_a;
    std::array<u32, samples_per_frame> sum_b;
    for (std::size_t n = 0; n < samples_per_frame; n++) {
        sum_a[n] = static_cast<u32>(out_a[n]);
        sum_b[n] = static_cast<u32>(out_b[n]);
    }
    static_assert(taps % 2 == 0);
    for (std::size_t k = 0; k < taps; k += 2) {
        const s32 a0 = h_a[k];
        const s32 a1 = h_a[k + 1];
        const s32 b0 = h_b[k];
        const s32 b1 = h_b[k + 1];
        const s32* x0_high = &x.high[history - k];
        const s32* x0_low = &x.low[history - k];
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            const s32 high0 = x0_high[n];
            const s32 high1 = x0_high[n - 1];
            const s32 low0 = x0_low[n];
            const s32 low1 = x0_low[n - 1];
            sum_a[n] += 2 * (static_cast<u32>(a0 * high0) + static_cast<u32>(a1 * high1)) +
                        static_cast<u32>((a0 * low0) >> 15) + static_cast<u32>((a1 * low1) >> 15);
            sum_b[n] += 2 * (static_cast<u32>(b0 * high0) + static_cast<u32>(b1 * high1)) +
                        static_cast<u32>((b0 * low0) >> 15) + static_cast<u32>((b1 * low1) >> 15);
        }
    }
    for (std::size_t n = 0; n < samples_per_frame; n++) {
        out_a[n] = static_cast<s32>(sum_a[n]);
        out_b[n] = static_cast<s32>(sum_b[n]);
    }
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
            const auto buffer = FirBuffer(std::span(history), x);
            const FirInput fir_input(buffer);
            for (std::size_t o = 0; o < 2; o++) {
                Fir(out[o], fir_input, headphone_fir[table_of_output[channel][o]]);
            }
        } else {
            constexpr std::size_t size = surround_speaker_taps - 1;
            const auto buffer =
                FirBuffer(std::span<s32, size>(history.data() + history.size() - size, size), x);
            const FirInput fir_input(buffer);
            for (std::size_t o = 0; o < 2; o++) {
                Fir(out[o], fir_input, speaker_fir[table_of_output[channel][o]]);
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
        const auto buffer = FirBuffer(std::span(special_history[o]), out[o]);
        Fir(direct[o], special_direct, cross[o], special_cross, FirInput(buffer));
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
