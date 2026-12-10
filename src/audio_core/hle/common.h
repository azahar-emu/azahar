// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <limits>
#include <span>
#include "audio_core/audio_types.h"
#include "common/common_types.h"

namespace AudioCore::HLE {

constexpr std::size_t num_sources = 24;

/// Representation of what the sources mix into.
struct IntermediateMixes {
    std::array<QuadFrame32, 3> mix{};
    /// Front channels that skip the surround processing.
    StereoFrame32 front_bypass{};
    /// Front channels that enter the surround processing after the panning filters.
    StereoFrame32 surround_front{};
};

/**
 * Converts a float to unsigned fixed point with the given number of fractional bits, as the DSP
 * firmware does. Negative and non-finite values convert to 0.
 * Note: On hardware, the mantissa is shifted in 32 bits, so large values wrap.
 */
constexpr u32 FloatToFixed(float value, u32 fraction_bits) {
    const u32 bits = std::bit_cast<u32>(value);
    const u32 exponent = (bits >> 23) & 0xFF;
    if ((bits >> 31) != 0 || exponent == 0 || exponent == 0xFF) {
        return 0;
    }
    const u64 mantissa = (bits & 0x7FFFFF) | 0x800000;
    const s32 shift = static_cast<s32>(exponent) - 150 + static_cast<s32>(fraction_bits);
    if (shift <= -32 || shift >= 32) {
        return 0;
    }
    return static_cast<u32>(shift < 0 ? mantissa >> -shift : (mantissa << shift) & 0xFFFFFFFF);
}

/// Multiplies by a Q15 value and floors the result, as the DSP firmware does.
constexpr s64 MulQ15(s64 value, s64 q15) {
    return (value * q15) >> 15;
}

template <typename T>
constexpr s16 Saturate16(T value) {
    return static_cast<s16>(std::clamp<T>(value, -32768, 32767));
}

constexpr s32 Saturate32(s64 value) {
    return static_cast<s32>(
        std::clamp<s64>(value, std::numeric_limits<s32>::min(), std::numeric_limits<s32>::max()));
}

constexpr s32 Wrap24(s64 value) {
    return static_cast<s32>(static_cast<u32>(value) << 8) >> 8;
}

// Hardware computes in 40-bit accumulators with saturation off, so results wrap.
constexpr s64 Wrap40(s64 value) {
    return static_cast<s64>(static_cast<u64>(value) << 24) >> 24;
}

constexpr s32 Low32(s64 value) {
    return static_cast<s32>(value);
}

// On hardware, the firmware multiplies 32-bit values from three 16-bit partial products and
// leaves out the product of the two high halves. A negative coefficient times a sample outside
// 0 to 65535 is off by 2^32.
constexpr s64 Multiply(s32 value, s16 coefficient) {
    const s64 value_high = value >> 16;
    const s64 value_low = static_cast<u16>(value);
    const s64 coef_high = coefficient < 0 ? -1 : 0;
    const s64 coef_low = static_cast<u16>(coefficient);
    return Wrap40(((value_high * coef_low + coef_high * value_low) << 16) + value_low * coef_low);
}

// Effect coefficients have 7 fractional bits.
constexpr s64 Round7(s64 value) {
    return Wrap40(value + 0x40) >> 7;
}

constexpr s32 Wrap32(s64 value) {
    return static_cast<s32>(static_cast<u32>(value));
}

template <std::size_t size>
constexpr s64 AbsSum(const std::array<s16, size>& values) {
    s64 sum = 0;
    for (const s16 v : values) {
        sum += v < 0 ? -v : v;
    }
    return sum;
}

constexpr s64 AbsMax(std::span<const s32> values) {
    s64 max = 0;
    for (const s32 value : values) {
        max = std::max<s64>(max, value < 0 ? -static_cast<s64>(value) : value);
    }
    return max;
}

/**
 * This performs the filter operation defined by FilterT::ProcessSample on the frame in-place.
 * FilterT::ProcessSample is called sequentially on the samples.
 */
template <typename FrameT, typename FilterT>
void FilterFrame(FrameT& frame, FilterT& filter) {
    std::transform(frame.begin(), frame.end(), frame.begin(),
                   [&filter](const auto& sample) { return filter.ProcessSample(sample); });
}

} // namespace AudioCore::HLE
