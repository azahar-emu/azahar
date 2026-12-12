// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include "audio_core/hle/common.h"
#include "audio_core/hle/effects.h"
#include "common/logging/log.h"

namespace AudioCore::HLE {

namespace {

// On hardware, a configuration with an outputs value above 4 is ignored, and the effect
// keeps its previous configuration and state (0xFFFF hangs the DSP).
bool ValidChannels(u16 channels) {
    return channels <= 4;
}

// On hardware, the firmware multiplies 32-bit values from three 16-bit partial products and
// leaves out the product of the two high halves. A negative coefficient times a sample outside
// 0 to 65535 is off by 2^32.
s64 Product(s32 value, s16 coefficient) {
    // The high half of a negative coefficient is -1, which leaves out -(value >> 16) << 32.
    const s64 product = static_cast<s64>(value) * coefficient;
    return coefficient < 0 ? product + (static_cast<s64>(value >> 16) << 32) : product;
}

/// The low 32 bits of Multiply, which the partial product left out does not reach.
s32 Product32(s32 value, s16 coefficient) {
    return static_cast<s32>(static_cast<u32>(value) * static_cast<u32>(coefficient));
}

/// The low 32 bits of Round7.
s32 Round7Low(s64 value) {
    return static_cast<s32>(static_cast<u64>(value + 0x40) >> 7);
}

s32 Add32(s32 a, s32 b) {
    return static_cast<s32>(static_cast<u32>(a) + static_cast<u32>(b));
}

s32 Sub32(s32 a, s32 b) {
    return static_cast<s32>(static_cast<u32>(a) - static_cast<u32>(b));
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

void EffectLine::Read(std::size_t channel, MonoFrame32& samples) const {
    const std::vector<s32>& line = buffer[channel];
    const std::size_t first = std::min(samples.size(), line.size() - pos);
    std::copy_n(line.begin() + pos, first, samples.begin());
    std::copy_n(line.begin(), samples.size() - first, samples.begin() + first);
}

void EffectLine::Write(std::size_t channel, const MonoFrame32& samples) {
    std::vector<s32>& line = buffer[channel];
    const std::size_t first = std::min(samples.size(), line.size() - pos);
    std::copy_n(samples.begin(), first, line.begin() + pos);
    std::copy_n(samples.begin() + first, samples.size() - first, line.begin());
}

void EffectLine::Advance() {
    pos += samples_per_frame;
    if (pos >= buffer[0].size()) {
        pos -= buffer[0].size();
    }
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

    // Perform hardware accurate math
    for (std::size_t channel = 0; channel < channels; channel++) {
        MonoFrame32 delayed;
        MonoFrame32 written;
        line.Read(channel, delayed);
        s32 channel_feedback = feedback[channel];
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            const s32 v = Sub32(frame[n][channel], Round7Low(Product(delayed[n], g)));
            const s32 w = Round7Low(Product(v, a) + channel_feedback);
            channel_feedback = Product32(w, b);
            written[n] = w;
            frame[n][channel] = delayed[n];
        }
        feedback[channel] = channel_feedback;
        line.Write(channel, written);
    }
    line.Advance();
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

    // Perform hardware accurate math
    for (std::size_t channel = 0; channel < channels; channel++) {
        MonoFrame32 x;
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            x[n] = frame[n][channel];
        }

        MonoFrame32 early;
        early_delay.Read(channel, early);
        early_delay.Write(channel, x);
        MonoFrame32 tail;
        pre_delay.Read(channel, tail);
        pre_delay.Write(channel, x);

        std::array<MonoFrame32, 2> comb_out;
        for (std::size_t i = 0; i < 2; i++) {
            MonoFrame32 written;
            comb[i].Read(channel, comb_out[i]);
            for (std::size_t n = 0; n < samples_per_frame; n++) {
                written[n] = Add32(tail[n], Round7Low(Product(comb_out[i][n], comb_coef[i])));
            }
            comb[i].Write(channel, written);
        }

        MonoFrame32 all_pass_delayed;
        MonoFrame32 all_pass_written;
        MonoFrame32 all_pass_out;
        all_pass.Read(channel, all_pass_delayed);
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            const s32 v = Add32(Sub32(comb_out[0][n], comb_out[1][n]),
                                Round7Low(Product(all_pass_delayed[n], all_pass_coef)));
            all_pass_written[n] = v;
            all_pass_out[n] = Sub32(all_pass_delayed[n], Round7Low(Product(v, all_pass_coef)));
        }
        all_pass.Write(channel, all_pass_written);

        s32 feedback = low_pass_feedback[channel];
        for (std::size_t n = 0; n < samples_per_frame; n++) {
            const s32 low_pass_out =
                Add32(Add32(Product32(all_pass_out[n], a), feedback), 0x40) >> 7;
            feedback = Product32(low_pass_out, b);

            // The early product is kept as 32 bits until it is added.
            frame[n][channel] =
                Round7Low(Product(low_pass_out, fused_g) + Product32(early[n], early_g));
        }
        low_pass_feedback[channel] = feedback;
    }
    early_delay.Advance();
    pre_delay.Advance();
    comb[0].Advance();
    comb[1].Advance();
    all_pass.Advance();
}

} // namespace AudioCore::HLE
