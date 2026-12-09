// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include "audio_core/hle/effects.h"
#include "common/logging/log.h"

namespace AudioCore::HLE {

namespace {

// Hardware computes in 40-bit accumulators with saturation off, so results wrap.
s64 Wrap40(s64 value) {
    return static_cast<s64>(static_cast<u64>(value) << 24) >> 24;
}

s32 Low32(s64 value) {
    return static_cast<s32>(value);
}

// On hardware, the firmware multiplies 32-bit values from three 16-bit partial products and
// leaves out the product of the two high halves. A negative coefficient times a sample outside
// 0 to 65535 is off by 2^32.
s64 Multiply(s32 value, s16 coefficient) {
    const s64 value_high = value >> 16;
    const s64 value_low = static_cast<u16>(value);
    const s64 coef_high = coefficient < 0 ? -1 : 0;
    const s64 coef_low = static_cast<u16>(coefficient);
    return Wrap40(((value_high * coef_low + coef_high * value_low) << 16) + value_low * coef_low);
}

// Coefficients have 7 fractional bits.
s64 Round7(s64 value) {
    return Wrap40(value + 0x40) >> 7;
}

// On hardware, a configuration with an outputs value above 4 is ignored, and the effect
// keeps its previous configuration and state (0xFFFF hangs the DSP).
bool ValidChannels(u16 channels) {
    return channels <= 4;
}

} // Anonymous namespace

void EffectLine::Reset(u16 frame_count) {
    // On hardware, a frame count of 0 makes a line of one frame.
    const u32 frames = std::max<u32>(frame_count, 1);
    const u32 samples = std::min<u32>(frames * samples_per_frame, max_samples);
    for (auto& channel : buffer) {
        channel.assign(samples, 0);
    }
    pos = 0;
}

void DelayEffect::Configure(const DspConfiguration::DelayEffect& config) {
    channels = config.outputs;
    g = static_cast<s16>(config.g);
    a = static_cast<s16>(config.a);
    b = static_cast<s16>(config.b);
    line.Reset(config.frame_count);
    feedback.fill(0);
}

void DelayEffect::ParseConfig(DspConfiguration::DelayEffect& config, std::size_t index) {
    if (!config.dirty_raw) {
        return;
    }

    // The firmware reads each field only when its own dirty bit is set. Disabling keeps the line,
    // and enabling again resumes it. Any other change resets the line.
    if (config.enable_dirty) {
        enabled = config.enable != 0;
    }
    if (config.other_dirty && ValidChannels(config.outputs)) {
        Configure(config);
    }

    LOG_DEBUG(Audio_DSP,
              "delay_effect[{}] dirty={:#x} enable={} outputs={} work_buffer_address=0x{:08X} "
              "frames={} g={} a={} b={}",
              index, static_cast<u16>(config.dirty_raw), static_cast<u16>(config.enable),
              static_cast<u16>(config.outputs), static_cast<u32>(config.work_buffer_address),
              static_cast<u16>(config.frame_count), static_cast<s16>(config.g),
              static_cast<s16>(config.a), static_cast<s16>(config.b));

    config.dirty_raw = 0;
}

void DelayEffect::ProcessFrame(QuadFrame32& frame) {
    if (!enabled || channels == 0) {
        return;
    }

    for (auto& sample : frame) {
        for (std::size_t channel = 0; channel < channels; channel++) {
            // Perform hardware accurate math
            const s32 delayed = line.Read(channel);
            const s64 v = Wrap40(sample[channel] - Round7(Multiply(delayed, g)));
            const s64 w = Round7(Wrap40(Multiply(Low32(v), a) + feedback[channel]));
            feedback[channel] = Low32(Multiply(Low32(w), b));
            line.Write(channel, w);
            sample[channel] = delayed;
        }
        line.Advance();
    }
}

void ReverbEffect::Configure(const DspConfiguration::ReverbEffect& config) {
    channels = config.outputs;
    early_g = static_cast<s16>(config.early_g);
    fused_g = static_cast<s16>(config.fused_g);
    all_pass_coef = static_cast<s16>(config.all_pass_coef);
    comb_coef[0] = static_cast<s16>(config.comb_coef[0]);
    comb_coef[1] = static_cast<s16>(config.comb_coef[1]);
    a = static_cast<s16>(config.a);
    b = static_cast<s16>(config.b);
    early_delay.Reset(config.early_delay_frame_count);
    pre_delay.Reset(config.pre_delay_frame_count);
    comb[0].Reset(config.comb_frame_count[0]);
    comb[1].Reset(config.comb_frame_count[1]);
    all_pass.Reset(config.all_pass_frame_count);
    low_pass_feedback.fill(0);
}

void ReverbEffect::ParseConfig(DspConfiguration::ReverbEffect& config, std::size_t index) {
    if (!config.dirty_raw) {
        return;
    }

    // The dirty bits work as in DelayEffect.
    if (config.enable_dirty) {
        enabled = config.enable != 0;
    }
    if (config.other_dirty && ValidChannels(config.outputs)) {
        Configure(config);
    }

    LOG_DEBUG(Audio_DSP,
              "reverb_effect[{}] dirty={:#x} enable={} outputs={} frames early={} pre={} "
              "comb={},{} all_pass={} early_g={} fused_g={} all_pass_coef={} comb_coef={},{} a={} "
              "b={}",
              index, static_cast<u16>(config.dirty_raw), static_cast<u16>(config.enable),
              static_cast<u16>(config.outputs), static_cast<u16>(config.early_delay_frame_count),
              static_cast<u16>(config.pre_delay_frame_count),
              static_cast<u16>(config.comb_frame_count[0]),
              static_cast<u16>(config.comb_frame_count[1]),
              static_cast<u16>(config.all_pass_frame_count), static_cast<s16>(config.early_g),
              static_cast<s16>(config.fused_g), static_cast<s16>(config.all_pass_coef),
              static_cast<s16>(config.comb_coef[0]), static_cast<s16>(config.comb_coef[1]),
              static_cast<s16>(config.a), static_cast<s16>(config.b));

    config.dirty_raw = 0;
}

void ReverbEffect::ProcessFrame(QuadFrame32& frame) {
    if (!enabled || channels == 0) {
        return;
    }

    for (auto& sample : frame) {
        for (std::size_t channel = 0; channel < channels; channel++) {
            // Perform hardware accurate math
            const s32 x = sample[channel];

            const s32 early = early_delay.Read(channel);
            early_delay.Write(channel, x);
            const s32 tail = pre_delay.Read(channel);
            pre_delay.Write(channel, x);

            std::array<s32, 2> comb_out;
            for (std::size_t i = 0; i < 2; i++) {
                comb_out[i] = comb[i].Read(channel);
                comb[i].Write(channel, Wrap40(tail + Round7(Multiply(comb_out[i], comb_coef[i]))));
            }

            const s32 all_pass_delayed = all_pass.Read(channel);
            const s64 v = Wrap40(static_cast<s64>(comb_out[0]) - comb_out[1] +
                                 Round7(Multiply(all_pass_delayed, all_pass_coef)));
            all_pass.Write(channel, v);
            const s64 all_pass_out =
                Wrap40(all_pass_delayed - Round7(Multiply(Low32(v), all_pass_coef)));

            const s32 low_pass_out = Low32(Wrap40(Multiply(Low32(all_pass_out), a) +
                                                  low_pass_feedback[channel] + 0x40)) >>
                                     7;
            low_pass_feedback[channel] = Low32(Multiply(low_pass_out, b));

            // The early product is kept as 32 bits until it is added.
            const s64 sum =
                Wrap40(Multiply(low_pass_out, fused_g) + Low32(Multiply(early, early_g)) + 0x40);
            sample[channel] = Low32(sum >> 7);
        }
        early_delay.Advance();
        pre_delay.Advance();
        comb[0].Advance();
        comb[1].Advance();
        all_pass.Advance();
    }
}

} // namespace AudioCore::HLE
