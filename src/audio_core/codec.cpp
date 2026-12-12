// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include "audio_core/audio_types.h"
#include "audio_core/codec.h"
#include "common/assert.h"
#include "common/common_types.h"

namespace AudioCore::Codec {

void DecodeADPCM(const u8* const data, const std::size_t sample_offset,
                 std::span<std::array<s16, 2>> output, const std::array<s16, 16>& adpcm_coeff,
                 ADPCMState& state) {
    // GC-ADPCM with scale factor and variable coefficients.
    // Frames are 8 bytes long containing 14 samples each.
    // Samples are 4 bits (one nibble) long.

    constexpr std::size_t FRAME_LEN = 8;
    constexpr std::size_t SAMPLES_PER_FRAME = 14;

    int yn1 = state.yn1, yn2 = state.yn2;

    const u8* frame = data + (sample_offset / SAMPLES_PER_FRAME) * FRAME_LEN;
    std::size_t nibblei = sample_offset % SAMPLES_PER_FRAME;
    std::size_t outputi = 0;
    while (outputi < output.size()) {
        const int frame_header = frame[0];
        const int scale_shift = frame_header & 0xF;
        const int idx = (frame_header >> 4) & 0x7;

        // Coefficients are fixed point with 11 bits fractional part.
        const int coef1 = adpcm_coeff[idx * 2 + 0];
        const int coef2 = adpcm_coeff[idx * 2 + 1];

        const auto decode = [&](int nibble) {
            // Decodes an audio sample. One nibble produces one sample.
            const int xn = nibble * (1 << scale_shift);
            // We first transform everything into 11 bit fixed point, perform the second order
            // digital filter, then transform back.
            // 0x400 == 0.5 in 11 bit fixed point.
            // Filter: y[n] = x[n] + 0.5 + c1 * y[n-1] + c2 * y[n-2]
            int val = ((xn << 11) + 0x400 + coef1 * yn1 + coef2 * yn2) >> 11;
            // Clamp to output range.
            val = std::clamp(val, -32768, 32767);
            // Advance output feedback.
            yn2 = yn1;
            yn1 = val;

            output[outputi++].fill(static_cast<s16>(val));
        };
        // The high nibble of a byte is the earlier sample.
        const auto high = [](u8 byte) { return static_cast<s8>(byte) >> 4; };
        const auto low = [](u8 byte) { return static_cast<s8>(byte << 4) >> 4; };

        const std::size_t end = std::min(SAMPLES_PER_FRAME, nibblei + (output.size() - outputi));
        if (nibblei % 2 != 0 && nibblei < end) {
            decode(low(frame[1 + nibblei / 2]));
            nibblei++;
        }
        for (; nibblei + 2 <= end; nibblei += 2) {
            const u8 byte = frame[1 + nibblei / 2];
            decode(high(byte));
            decode(low(byte));
        }
        if (nibblei < end) {
            decode(high(frame[1 + nibblei / 2]));
        }
        nibblei = 0;
        frame += FRAME_LEN;
    }

    state.yn1 = static_cast<s16>(yn1);
    state.yn2 = static_cast<s16>(yn2);
}

void DecodePCM8(const unsigned num_channels, const u8* const data,
                std::span<std::array<s16, 2>> output) {
    ASSERT(num_channels == 1 || num_channels == 2);

    const auto decode_sample = [](u8 sample) {
        return static_cast<s16>(static_cast<u16>(sample) << 8);
    };

    if (num_channels == 1) {
        for (std::size_t i = 0; i < output.size(); i++) {
            output[i].fill(decode_sample(data[i]));
        }
    } else {
        for (std::size_t i = 0; i < output.size(); i++) {
            output[i][0] = decode_sample(data[i * 2 + 0]);
            output[i][1] = decode_sample(data[i * 2 + 1]);
        }
    }
}

void DecodePCM16(const unsigned num_channels, const u8* const data,
                 std::span<std::array<s16, 2>> output) {
    ASSERT(num_channels == 1 || num_channels == 2);

    if (num_channels == 1) {
        for (std::size_t i = 0; i < output.size(); i++) {
            s16 sample;
            std::memcpy(&sample, data + i * sizeof(s16), sizeof(s16));
            output[i].fill(sample);
        }
    } else {
        std::memcpy(output.data(), data, output.size() * 2 * sizeof(s16));
    }
}
} // namespace AudioCore::Codec
