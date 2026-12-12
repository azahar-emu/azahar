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

/**
 * The low 32 bits of MulQ15 for a Q15 value from -32768 to 32768, in 32-bit arithmetic.
 * (value * q15 / 2^15) is (2 * (value >> 16) * q15 + (value & 0xFFFF) * q15 / 2^15), where both
 * products fit in 32 bits and the first term is an integer.
 */
constexpr s32 MulQ15Low32(s32 value, s32 q15) {
    return static_cast<s32>(2 * static_cast<u32>((value >> 16) * q15) +
                            static_cast<u32>(((value & 0xFFFF) * q15) >> 15));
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

} // namespace AudioCore::HLE
