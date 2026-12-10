// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <cstddef>
#include "audio_core/hle/common.h"
#include "audio_core/hle/mixers.h"
#include "common/assert.h"
#include "common/logging/log.h"

namespace AudioCore::HLE {

namespace {

u16 VolumeToFixed(float volume) {
    return static_cast<u16>(std::min<u32>(FloatToFixed(volume, 15), 0x7FFF));
}

void ScaleFrame(QuadFrame32& frame, u16 volume) {
    for (auto& sample : frame) {
        for (auto& value : sample) {
            value = static_cast<s32>(MulQ15(value, volume));
        }
    }
}

} // Anonymous namespace

void Mixers::Reset() {
    current_frame.fill({});
    state = {};
}

void Mixers::Sleep() {
    backup_state = state;
    backup_frame = current_frame;
}

void Mixers::Wakeup() {
    state = backup_state;
    current_frame = backup_frame;
    backup_state = {};
    backup_frame.fill({});
}

DspStatus Mixers::Tick(DspConfiguration& config, IntermediateMixSamples& aux_samples,
                       const std::array<QuadFrame32, 3>& input) {
    state.intermediate_mix_buffer[0] = input[0];
    ProcessAuxBus(0, aux_samples.mix1, input[1]);
    ProcessAuxBus(1, aux_samples.mix2, input[2]);

    MixCurrentFrame();

    // The new configuration applies from the next frame, as the DSP firmware does
    ParseConfig(config);

    return GetCurrentStatus();
}

void Mixers::ParseConfig(DspConfiguration& config) {
    if (!config.dirty_raw) {
        return;
    }

    if (config.aux_bus_enable_0_dirty) {
        config.aux_bus_enable_0_dirty.Assign(0);
        state.aux_bus_enable[0] = config.aux_bus_enable[0] != 0;
        LOG_TRACE(Audio_DSP, "mixers aux_bus_enable[0] = {}", config.aux_bus_enable[0]);
    }

    if (config.aux_bus_enable_1_dirty) {
        config.aux_bus_enable_1_dirty.Assign(0);
        state.aux_bus_enable[1] = config.aux_bus_enable[1] != 0;
        LOG_TRACE(Audio_DSP, "mixers aux_bus_enable[1] = {}", config.aux_bus_enable[1]);
    }

    if (config.master_volume_dirty) {
        config.master_volume_dirty.Assign(0);
        state.master_volume = config.master_volume;
        LOG_TRACE(Audio_DSP, "mixers master_volume = {}", config.master_volume);
    }

    if (config.aux_return_volume_0_dirty) {
        config.aux_return_volume_0_dirty.Assign(0);
        state.aux_return_volume[0] = VolumeToFixed(config.aux_return_volume[0]);
        LOG_TRACE(Audio_DSP, "mixers aux_return_volume[0] = {}", config.aux_return_volume[0]);
    }

    if (config.aux_return_volume_1_dirty) {
        config.aux_return_volume_1_dirty.Assign(0);
        state.aux_return_volume[1] = VolumeToFixed(config.aux_return_volume[1]);
        LOG_TRACE(Audio_DSP, "mixers aux_return_volume[1] = {}", config.aux_return_volume[1]);
    }

    if (config.output_format_dirty) {
        config.output_format_dirty.Assign(0);
        state.output_format = config.output_format;
        LOG_TRACE(Audio_DSP, "mixers output_format = {}",
                  static_cast<std::size_t>(config.output_format));
    }

    if (config.delay_effect_0_dirty) {
        config.delay_effect_0_dirty.Assign(0);
        state.delay_effect[0].ParseConfig(config.delay_effect[0], 0);
    }

    if (config.delay_effect_1_dirty) {
        config.delay_effect_1_dirty.Assign(0);
        state.delay_effect[1].ParseConfig(config.delay_effect[1], 1);
    }

    if (config.reverb_effect_0_dirty) {
        config.reverb_effect_0_dirty.Assign(0);
        state.reverb_effect[0].ParseConfig(config.reverb_effect[0], 0);
    }

    if (config.reverb_effect_1_dirty) {
        config.reverb_effect_1_dirty.Assign(0);
        state.reverb_effect[1].ParseConfig(config.reverb_effect[1], 1);
    }

    if (config.headphones_connected_dirty) {
        config.headphones_connected_dirty.Assign(0);
        // Do nothing. (Note: Whether headphones are connected does affect coefficients used for
        // surround sound.)
        LOG_TRACE(Audio_DSP, "mixers headphones_connected={}", config.headphones_connected);
    }

    if (config.dirty_raw) {
        LOG_DEBUG(Audio_DSP, "mixers remaining_dirty={:x}", config.dirty_raw);
    }

    config.dirty_raw = 0;
}

static s16 ClampToS16(s32 value) {
    return static_cast<s16>(std::clamp(value, -32768, 32767));
}

static std::array<s16, 2> AddAndClampToS16(const std::array<s16, 2>& a,
                                           const std::array<s16, 2>& b) {
    return {ClampToS16(static_cast<s32>(a[0]) + static_cast<s32>(b[0])),
            ClampToS16(static_cast<s32>(a[1]) + static_cast<s32>(b[1]))};
}

void Mixers::DownmixAndMixIntoCurrentFrame(float gain, const QuadFrame32& samples) {
    // TODO(merry): Limiter. (Currently we're performing final mixing assuming a disabled limiter.)

    switch (state.output_format) {
    case OutputFormat::Mono:
        std::transform(
            current_frame.begin(), current_frame.end(), samples.begin(), current_frame.begin(),
            [gain](const std::array<s16, 2>& accumulator,
                   const std::array<s32, 4>& sample) -> std::array<s16, 2> {
                // Downmix to mono
                s16 mono = ClampToS16(static_cast<s32>(
                    (gain * sample[0] + gain * sample[1] + gain * sample[2] + gain * sample[3]) /
                    2));
                // Mix into current frame
                return AddAndClampToS16(accumulator, {mono, mono});
            });
        return;

    case OutputFormat::Surround:
        // TODO(merry): Implement surround sound.
        // fallthrough

    case OutputFormat::Stereo:
        std::transform(
            current_frame.begin(), current_frame.end(), samples.begin(), current_frame.begin(),
            [gain](const std::array<s16, 2>& accumulator,
                   const std::array<s32, 4>& sample) -> std::array<s16, 2> {
                // Downmix to stereo
                s16 left = ClampToS16(static_cast<s32>(gain * sample[0] + gain * sample[2]));
                s16 right = ClampToS16(static_cast<s32>(gain * sample[1] + gain * sample[3]));
                // Mix into current frame
                return AddAndClampToS16(accumulator, {left, right});
            });
        return;
    }

    UNREACHABLE_MSG("Invalid output_format {}", static_cast<std::size_t>(state.output_format));
}

void Mixers::ProcessAuxBus(std::size_t bus, IntermediateMixSamples::Samples& aux_samples,
                           const QuadFrame32& input) {
    // NOTE: aux_samples.pcm32 annoyingly has its dimensions in reverse order to QuadFrame32.
    QuadFrame32& buffer = state.intermediate_mix_buffer[bus + 1];

    // The firmware reads the aux return from the bank it writes the aux send, before writing
    // the send, so the ARM11 returns the send of two frames before. A bus that is off but has an
    // effect enabled works the same with its own mix in place of the return.
    if (state.aux_bus_enable[bus]) {
        for (std::size_t sample = 0; sample < samples_per_frame; sample++) {
            for (std::size_t channel = 0; channel < 4; channel++) {
                buffer[sample][channel] = aux_samples.pcm32[channel][sample];
                aux_samples.pcm32[channel][sample] = input[sample][channel];
            }
        }
    } else if (IsBusActive(bus)) {
        buffer = input;
    } else {
        for (std::size_t sample = 0; sample < samples_per_frame; sample++) {
            for (std::size_t channel = 0; channel < 4; channel++) {
                aux_samples.pcm32[channel][sample] = input[sample][channel];
            }
        }
        return;
    }

    // A return volume of 0 mutes the bus without scaling it.
    state.delay_effect[bus].ProcessFrame(buffer);
    state.reverb_effect[bus].ProcessFrame(buffer);
    if (state.aux_return_volume[bus] != 0) {
        ScaleFrame(buffer, state.aux_return_volume[bus]);
    }

    // On hardware, a bus that is off sends its mix after its effects and return volume.
    if (!state.aux_bus_enable[bus]) {
        for (std::size_t sample = 0; sample < samples_per_frame; sample++) {
            for (std::size_t channel = 0; channel < 4; channel++) {
                aux_samples.pcm32[channel][sample] = buffer[sample][channel];
            }
        }
    }
}

bool Mixers::IsBusActive(std::size_t bus) const {
    return state.aux_bus_enable[bus] || state.delay_effect[bus].IsEnabled() ||
           state.reverb_effect[bus].IsEnabled();
}

void Mixers::MixCurrentFrame() {
    current_frame.fill({});

    // The master volume scales every mix, and an aux bus only reaches the output when it is on
    // or has an effect enabled.
    DownmixAndMixIntoCurrentFrame(state.master_volume, state.intermediate_mix_buffer[0]);
    for (std::size_t bus = 0; bus < 2; bus++) {
        if (IsBusActive(bus) && state.aux_return_volume[bus] != 0) {
            DownmixAndMixIntoCurrentFrame(state.master_volume,
                                          state.intermediate_mix_buffer[bus + 1]);
        }
    }

    // TODO(merry): Compressor. (We currently assume a disabled compressor.)
}

DspStatus Mixers::GetCurrentStatus() const {
    DspStatus status;
    status.unknown = 0;
    status.dropped_frames = 0;
    return status;
}

} // namespace AudioCore::HLE
