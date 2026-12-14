// Copyright 2016-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <span>
#include "audio_core/codec.h"
#include "audio_core/hle/common.h"
#include "audio_core/hle/legacy_state.h"
#include "audio_core/hle/source.h"
#include "audio_core/interpolate.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/memory.h"

namespace AudioCore::HLE {

namespace {

u16 GainToFixed(float gain) {
    return static_cast<u16>(std::min<u32>(FloatToFixed(gain, 15), 0xFFFF));
}

} // Anonymous namespace

SourceStatus::Status Source::Tick(SourceConfiguration::Configuration& config,
                                  const s16_le (&adpcm_coeffs)[16],
                                  IntermediateMixes& intermediate_mixes) {
    if (state.enabled) {
        GenerateFrame();
    }
    for (std::size_t mix = 0; mix < intermediate_mixes.mix.size(); mix++) {
        MixInto(intermediate_mixes, mix);
    }

    // A reset stops the source, so a source enabled in the same frame starts again.
    const bool was_enabled = state.enabled && !config.reset_flag;
    ParseConfig(config, adpcm_coeffs);
    AdvanceBuffers();
    if (!was_enabled && state.enabled && !state.fade_in) {
        state.played_gain = state.gain;
    }

    return GetCurrentStatus();
}

void Source::MixInto(IntermediateMixes& mixes, std::size_t intermediate_mix_id) {
    if (!state.enabled) {
        return;
    }
    // A source whose front channels enter the surround processing play nothing else.
    if (state.surround_front && intermediate_mix_id != 0) {
        return;
    }

    const std::array<u16, 4>& gains = state.gain[intermediate_mix_id];
    std::array<u16, 4>& played_gains = state.played_gain[intermediate_mix_id];
    if (gains == played_gains && gains == std::array<u16, 4>{}) {
        return;
    }

    QuadFrame32& quad = mixes.mix[intermediate_mix_id];
    StereoFrame32* front = nullptr;
    if (intermediate_mix_id == 0 && state.front_bypass) {
        front = &mixes.front_bypass;
    } else if (state.surround_front) {
        front = &mixes.surround_front;
    }
    if (!front) {
        MixGains(quad, gains, played_gains);
    } else {
        QuadFrame32 mixed{};
        MixGains(mixed, gains, played_gains);
        for (std::size_t samplei = 0; samplei < samples_per_frame; samplei++) {
            for (std::size_t channel = 0; channel < 2; channel++) {
                (*front)[samplei][channel] += mixed[samplei][channel];
                if (!state.surround_front) {
                    quad[samplei][channel + 2] += mixed[samplei][channel + 2];
                }
            }
        }
    }
    played_gains = gains;
}

void Source::MixGains(QuadFrame32& dest, const std::array<u16, 4>& gains,
                      const std::array<u16, 4>& played_gains) const {
    if (gains == played_gains) {
        const std::array<s32, 4> gain{gains[0], gains[1], gains[2], gains[3]};
        for (std::size_t samplei = 0; samplei < samples_per_frame; samplei++) {
            const s32 left = current_frame[samplei][0];
            const s32 right = current_frame[samplei][1];
            dest[samplei][0] += (left * gain[0]) >> 15;
            dest[samplei][1] += (right * gain[1]) >> 15;
            dest[samplei][2] += (left * gain[2]) >> 15;
            dest[samplei][3] += (right * gain[3]) >> 15;
        }
        return;
    }

    // The firmware ramps the gains over the frame in steps of 409/65536 of the difference. Only
    // bits 16 to 31 of the ramp are used, so it is computed modulo 2^32.
    // The difference wraps as a 16-bit value, so a change of 1.0 or more ramps
    // the wrong way.
    std::array<u32, 4> start;
    std::array<u32, 4> step;
    for (std::size_t channel = 0; channel < 4; channel++) {
        start[channel] = static_cast<u32>(played_gains[channel]) << 16;
        step[channel] =
            static_cast<u32>(409 * static_cast<s16>(gains[channel] - played_gains[channel]));
    }
    for (std::size_t samplei = 0; samplei < samples_per_frame; samplei++) {
        const u32 n = static_cast<u32>(samplei);
        const auto gain = [&](std::size_t channel) {
            return static_cast<s32>((start[channel] + step[channel] * n) >> 16);
        };
        const s32 left = current_frame[samplei][0];
        const s32 right = current_frame[samplei][1];
        dest[samplei][0] += (left * gain(0)) >> 15;
        dest[samplei][1] += (right * gain(1)) >> 15;
        dest[samplei][2] += (left * gain(2)) >> 15;
        dest[samplei][3] += (right * gain(3)) >> 15;
    }
}

void Source::Reset() {
    current_frame.fill({});
    state = {};
}

void Source::SaveSleepState(SourceSleepRecord& record) const {
    record = {};
    // The firmware stores here the pointers to the internal source structures,
    // we do not need them unless we wanted to have interoperability between
    // HLE and LLE. For the HOME menu firmware, those are:
    // {0x18E0 + 6 * source_id, 0x4234 + 0x45 * source_id}
    record.firmware_pointers = {};
    const bool adpcm = state.format == Format::ADPCM;
    record.decoder_flags = adpcm ? (state.current_buffer_from_queue ? 0xE : 0x2) : 0;
    record.physical_address = state.current_buffer_physical_address;
    record.length[0] = state.current_buffer_length;
    record.length[1] = state.current_buffer_length;
    record.queue_next.Assign(state.queue_next);
    record.queue_filled.Assign(state.queue_filled);
    record.is_looping.Assign(state.current_buffer_is_looping);
    record.is_playing.Assign(state.enabled);
    record.keeps_adpcm_history.Assign(adpcm && state.current_buffer_from_queue &&
                                      !state.current_buffer_adpcm_dirty);
    record.fposition = static_cast<u32>(state.interp_state.fposition);
    record.flags1_raw = static_cast<u16>(
        static_cast<u16>(state.mono_or_stereo) | static_cast<u16>(state.format) << 2 |
        state.front_bypass << 4 | state.fade_in << 5 | state.surround_front << 6);
    record.queue_mask = state.queue_mask;
    // HLE reads the ADPCM predictor and scale from the samples, so they are left unset.
    for (std::size_t i = 0; i < state.queue.size(); i++) {
        const Buffer& b = state.queue[i];
        auto& entry = record.queue[i];
        entry.physical_address = b.physical_address;
        entry.length = b.length;
        entry.adpcm_yn[0] = b.adpcm_yn[0];
        entry.adpcm_yn[1] = b.adpcm_yn[1];
        entry.adpcm_dirty = b.adpcm_dirty;
        entry.is_looping = b.is_looping;
        entry.buffer_id = b.buffer_id;
    }
    for (std::size_t i = 0; i < state.adpcm_coeffs.size(); i++) {
        record.adpcm_coeffs[i] = state.adpcm_coeffs[i];
    }
    record.adpcm_yn = {state.adpcm_state.yn1, state.adpcm_state.yn2};
    // An embedded buffer without adpcm_dirty restarts its loops from zero.
    if (state.current_buffer_from_queue || state.current_buffer_adpcm_dirty) {
        record.buffer_adpcm_yn = {static_cast<s16>(state.current_buffer_adpcm_yn[0]),
                                  static_cast<s16>(state.current_buffer_adpcm_yn[1])};
    }
}

void Source::RestoreSleepState(const SourceSleepRecord& record,
                               const SourceStatus::Status& status) {
    Reset();
    // On hardware, a wakeup keeps only the playback state. The gains, rate, interpolation,
    // filters and interpolator history are zero until the application writes them again.
    state.rate_step = 0;
    state.enabled = status.is_enabled != 0;
    state.buffer_update = status.current_buffer_id_dirty != 0;
    state.sync_count = status.sync_count;
    state.current_buffer_id = status.current_buffer_id;
    state.last_buffer_id = status.last_buffer_id;

    const u16 flags1 = record.flags1_raw;
    state.mono_or_stereo = static_cast<MonoOrStereo>(flags1 & 3);
    state.format = static_cast<Format>((flags1 >> 2) & 3);
    state.front_bypass = (flags1 >> 4) & 1;
    state.fade_in = (flags1 >> 5) & 1;
    state.surround_front = (flags1 >> 6) & 1;

    state.current_buffer_physical_address = record.physical_address;
    state.current_buffer_length = record.length[0];
    state.current_buffer_is_looping = record.is_looping != 0;
    state.current_buffer_from_queue = (record.decoder_flags & 0xC) != 0;
    state.current_buffer_adpcm_dirty = record.keeps_adpcm_history == 0;
    state.current_buffer_adpcm_yn = {static_cast<u16>(record.buffer_adpcm_yn[0]),
                                     static_cast<u16>(record.buffer_adpcm_yn[1])};

    if (!state.current_buffer_from_queue) {
        state.embedded_buffer = Buffer{
            state.current_buffer_physical_address, state.current_buffer_length,
            state.current_buffer_adpcm_yn,         state.current_buffer_adpcm_dirty,
            state.current_buffer_is_looping,       state.current_buffer_id,
        };
    }

    state.queue_mask = record.queue_mask;
    state.queue_filled = static_cast<u8>(record.queue_filled.Value());
    state.queue_next = static_cast<u8>(record.queue_next.Value());
    for (std::size_t i = 0; i < state.queue.size(); i++) {
        const auto& entry = record.queue[i];
        state.queue[i] = Buffer{
            entry.physical_address, entry.length,          {entry.adpcm_yn[0], entry.adpcm_yn[1]},
            entry.adpcm_dirty != 0, entry.is_looping != 0, entry.buffer_id,
        };
    }

    for (std::size_t i = 0; i < state.adpcm_coeffs.size(); i++) {
        state.adpcm_coeffs[i] = record.adpcm_coeffs[i];
    }
    state.adpcm_state.yn1 = record.adpcm_yn[0];
    state.adpcm_state.yn2 = record.adpcm_yn[1];
    state.interp_state.fposition = record.fposition;
    const u32 position = status.buffer_position;
    if (position != 0) {
        // The reported position is the next sample to read. The interpolator history also held
        // the sample before it. On wakeup that history is cleared, but for ADPCM it is the
        // decoder history, which is restored.
        const s16 kept = state.format == Format::ADPCM ? state.adpcm_state.yn1 : 0;
        state.current_sample_number = position - 1;
        state.current_buffer_played = true;
        state.current_buffer.clear();
        state.current_buffer.Append(1)[0] = {kept, kept};
        if (AudioInterp::ClearHistory(state.interp_state)) {
            state.current_buffer.clear();
            state.current_sample_number++;
            state.current_buffer_played = false;
            LoadAdpcmHistory();
        } else if (state.format == Format::ADPCM) {
            state.interp_state.xn1.fill(state.adpcm_state.yn2);
        }
    }
}

void Source::SetMemory(Memory::MemorySystem& memory) {
    memory_system = &memory;
}

void Source::ParseConfig(SourceConfiguration::Configuration& config,
                         const s16_le (&adpcm_coeffs)[16]) {
    if (!config.dirty_raw) {
        return;
    }

    if (config.reset_flag) {
        config.reset_flag.Assign(0);
        // On hardware, a reset only disables the source, clears its buffer ids and empties
        // the queue, and clears the interpolator history. For ADPCM the two newest samples
        // of the history are used as the decoder history and are kept. The current buffer,
        // its position and every parameter are kept.
        state.enabled = false;
        if (state.format != Format::ADPCM) {
            ClearInterpolatorHistory();
        } else {
            state.interp_state.xn3 = {};
            state.interp_state.xn2 = {};
        }
        state.current_buffer_id = 0;
        state.last_buffer_id = 0;
        state.queue_filled = 0;
        state.queue_next = 0;
        LOG_TRACE(Audio_DSP, "source_id={} reset", source_id);
    }

    if (config.partial_reset_flag) {
        config.partial_reset_flag.Assign(0);
        state.queue_filled = 0;
        state.queue_next = 0;
        LOG_TRACE(Audio_DSP, "source_id={} partial_reset", source_id);
    }

    if (config.enable_dirty) {
        config.enable_dirty.Assign(0);
        state.enabled = config.enable != 0;
        LOG_TRACE(Audio_DSP, "source_id={} enable={}", source_id, state.enabled);
    }

    if (config.sync_count_dirty) {
        config.sync_count_dirty.Assign(0);
        state.sync_count = config.sync_count;
        LOG_TRACE(Audio_DSP, "source_id={} sync={}", source_id, state.sync_count);
    }

    if (config.rate_multiplier_dirty) {
        config.rate_multiplier_dirty.Assign(0);
        const float rate = config.rate_multiplier;
        state.rate_step = AudioInterp::RateToStep(rate);
        LOG_TRACE(Audio_DSP, "source_id={} rate={} step={:#x}", source_id, rate, state.rate_step);
    }

    if (config.adpcm_coefficients_dirty) {
        config.adpcm_coefficients_dirty.Assign(0);
        std::transform(adpcm_coeffs, adpcm_coeffs + state.adpcm_coeffs.size(),
                       state.adpcm_coeffs.begin(),
                       [](const auto& coeff) { return static_cast<s16>(coeff); });
        LOG_TRACE(Audio_DSP, "source_id={} adpcm update", source_id);
    }

    if (config.gain_0_dirty) {
        config.gain_0_dirty.Assign(0);
        std::transform(config.gain[0], config.gain[0] + state.gain[0].size(), state.gain[0].begin(),
                       GainToFixed);
        LOG_TRACE(Audio_DSP, "source_id={} gain 0 update", source_id);
    }

    if (config.gain_1_dirty) {
        config.gain_1_dirty.Assign(0);
        std::transform(config.gain[1], config.gain[1] + state.gain[1].size(), state.gain[1].begin(),
                       GainToFixed);
        LOG_TRACE(Audio_DSP, "source_id={} gain 1 update", source_id);
    }

    if (config.gain_2_dirty) {
        config.gain_2_dirty.Assign(0);
        std::transform(config.gain[2], config.gain[2] + state.gain[2].size(), state.gain[2].begin(),
                       GainToFixed);
        LOG_TRACE(Audio_DSP, "source_id={} gain 2 update", source_id);
    }

    if (config.filters_enabled_dirty) {
        config.filters_enabled_dirty.Assign(0);
        state.filters.Enable(static_cast<bool>(config.simple_filter_enabled),
                             static_cast<bool>(config.biquad_filter_enabled));
        LOG_TRACE(Audio_DSP, "source_id={} enable_simple={} enable_biquad={}", source_id,
                  config.simple_filter_enabled.Value(), config.biquad_filter_enabled.Value());
    }

    if (config.simple_filter_dirty) {
        config.simple_filter_dirty.Assign(0);
        state.filters.Configure(config.simple_filter);
        LOG_TRACE(Audio_DSP, "source_id={} simple filter update", source_id);
    }

    if (config.biquad_filter_dirty) {
        config.biquad_filter_dirty.Assign(0);
        state.filters.Configure(config.biquad_filter);
        LOG_TRACE(Audio_DSP, "source_id={} biquad filter update", source_id);
    }

    if (config.interpolation_dirty) {
        config.interpolation_dirty.Assign(0);
        state.interpolation_mode = config.interpolation_mode;
        // The top bit of the table is ignored.
        state.polyphase_table = config.polyphase_table & 0x7F;
        LOG_TRACE(Audio_DSP, "source_id={} interpolation_mode={} polyphase_table={}", source_id,
                  static_cast<std::size_t>(state.interpolation_mode), state.polyphase_table);
    }

    if (config.format_dirty || config.embedded_buffer_dirty) {
        config.format_dirty.Assign(0);
        state.format = config.format;
        LOG_TRACE(Audio_DSP, "source_id={} format={}", source_id,
                  static_cast<std::size_t>(state.format));
    }

    if (config.mono_or_stereo_dirty || config.embedded_buffer_dirty) {
        config.mono_or_stereo_dirty.Assign(0);
        state.mono_or_stereo = config.mono_or_stereo;
        LOG_TRACE(Audio_DSP, "source_id={} mono_or_stereo={}", source_id,
                  static_cast<std::size_t>(state.mono_or_stereo));
    }

    std::optional<u32> play_position;
    if (config.play_position_dirty) {
        config.play_position_dirty.Assign(0);
        play_position = config.play_position;
    }

    if (config.partial_embedded_buffer_dirty) {
        config.partial_embedded_buffer_dirty.Assign(0);

        // Changes the length and looping flag of the current buffer, whether it came from the
        // queue or not, if it has the given buffer_id.
        if (config.buffer_id == state.current_buffer_id) {
            state.current_buffer_length = config.length;
            state.current_buffer_is_looping = config.is_looping != 0;

            // Samples read past the new end are dropped, except for the first one, which the
            // firmware has taken into its interpolator history. A position past the new end ends
            // the pass.
            const u32 end = state.current_buffer_length;
            const std::size_t keep = std::max<std::size_t>(
                1, state.carried_samples +
                       (end > state.current_sample_number ? end - state.current_sample_number : 0));
            if (state.current_buffer.size() > keep) {
                state.current_buffer.resize(keep);
            }
        }
        LOG_TRACE(Audio_DSP, "partially updating embedded buffer addr={:#010x} len={} id={}",
                  state.current_buffer_physical_address, static_cast<u32>(config.length),
                  config.buffer_id);
    }

    if (config.embedded_buffer_dirty) {
        config.embedded_buffer_dirty.Assign(0);
        // HACK
        // Luigi's Mansion Dark Moon configures the embedded buffer with an extremely large length.
        // The game seems to subtract a value it reads from the DSP and the result underflows. This
        // does not happen with LLE, so another HLE difference is the likely cause. Until it is
        // found, such buffers are skipped instead of playing memory far past the sample data.
        if (static_cast<s32>(config.length) < 0) {
            LOG_ERROR(
                Audio_DSP,
                "Skipping embedded buffer sample! Application passed in improper value for length. "
                "addr {:X} length {:X}",
                static_cast<u32>(config.physical_address), static_cast<u32>(config.length));
        } else {
            // The embedded buffer replaces the current buffer and empties the queue, but the next
            // queue slot to play stays the same.
            state.embedded_buffer = Buffer{
                config.physical_address,
                config.length,
                {config.adpcm_yn[0], config.adpcm_yn[1]},
                static_cast<bool>(config.adpcm_dirty),
                static_cast<bool>(config.is_looping),
                config.buffer_id,
                play_position.value_or(0),
                play_position.has_value(),
            };
            state.embedded_buffer_pending = true;
            state.queue_filled = 0;
            state.fade_in = config.fade_in != 0;
            state.front_bypass = config.front_bypass != 0;
            state.surround_front = config.surround_front != 0;
        }
        LOG_TRACE(Audio_DSP, "enqueuing embedded addr={:#010x} len={} id={} start={}",
                  static_cast<u32>(config.physical_address), static_cast<u32>(config.length),
                  config.buffer_id, play_position.value_or(0));
    }

    if (config.loop_related_dirty && config.loop_related != 0) {
        config.loop_related_dirty.Assign(0);
        LOG_WARNING(Audio_DSP, "Unhandled complex loop with loop_related={:#010x}",
                    static_cast<u32>(config.loop_related));
    }

    if (config.buffer_queue_dirty) {
        config.buffer_queue_dirty.Assign(0);
        state.queue_mask = config.buffers_dirty;
        for (std::size_t i = 0; i < 4; i++) {
            if (config.buffers_dirty & (1 << i)) {
                const auto& b = config.buffers[i];
                if (static_cast<s32>(b.length) < 0) {
                    LOG_ERROR(Audio_DSP,
                              "Skipping buffer queue sample! Game passed in improper value for "
                              "length. addr {:X} length {:X}",
                              static_cast<u32>(b.physical_address), static_cast<u32>(b.length));
                } else {
                    state.queue[i] = Buffer{
                        b.physical_address, b.length,          {b.adpcm_yn[0], b.adpcm_yn[1]},
                        b.adpcm_dirty != 0, b.is_looping != 0, b.buffer_id,
                    };
                    state.queue_filled |= static_cast<u8>(1 << i);
                }
                LOG_TRACE(Audio_DSP, "enqueuing queued {} addr={:#010x} len={} id={}", i,
                          static_cast<u32>(b.physical_address), static_cast<u32>(b.length),
                          b.buffer_id);
            }
        }
        config.buffers_dirty = 0;
    }

    if (config.dirty_raw) {
        LOG_DEBUG(Audio_DSP, "source_id={} remaining_dirty={:x}", source_id, config.dirty_raw);
    }

    config.dirty_raw = 0;
}

void Source::AdvanceBuffers() {
    if (state.embedded_buffer_pending) {
        DequeueBuffer();
        return;
    }
    // The interpolator holds the next sample, so it ends a buffer when one sample
    // is left. That sample is read now and carried to play before the next buffer.
    if (!state.enabled || RemainingSamples() > 1 || state.current_buffer_is_looping) {
        return;
    }
    if (RemainingSamples() == 1) {
        ReadSamples(state.carried_samples + 1);
    }
    if (DequeueBuffer()) {
        return;
    }
    state.enabled = false;
    state.buffer_update = true;
    state.last_buffer_id = state.current_buffer_id;
    state.current_buffer_id = 0;
}

void Source::GenerateFrame() {
    current_frame.fill({});

    if (state.rate_step == 0) {
        // On hardware, a rate of exactly +0.0 holds the position and plays silence.
        return;
    }

    std::size_t frame_position = 0;
    while (frame_position < current_frame.size()) {
        if (CurrentBufferFinished()) {
            if (state.current_buffer_is_looping) {
                RestartLoop();
            } else if (!DequeueBuffer()) {
                PlayStreamEnd(frame_position);
                break;
            }
        }

        if ((state.rate_step >> 31) != 0 && !state.current_buffer_is_looping) {
            // On hardware, a step with bit 31 set ends a non looping buffer immediately.
            state.current_buffer.clear();
            state.carried_samples = 0;
            state.current_sample_number = state.current_buffer_length;
            continue;
        }

        const std::size_t needed = AudioInterp::InputSamplesNeeded(
            state.interp_state, state.rate_step, current_frame.size() - frame_position);
        ReadSamples(needed);
        if (state.current_buffer.size() < needed) {
            LoadNextAdpcmHistoryEarly();
        }
        if (state.current_buffer.empty()) {
            if (state.current_buffer_is_looping) {
                // A looping buffer without samples would never end.
                break;
            }
            continue;
        }

        // AudioInterp consumes samples from current_buffer and already preserves
        // its own fractional phase/history. Use what it actually consumed instead
        // of reconstructing the source position with a truncated float product.
        const std::size_t input_size_before = state.current_buffer.size();

        Interpolate(frame_position);

        const std::size_t input_size_after = state.current_buffer.size();
        ASSERT(input_size_after <= input_size_before);
        const u32 consumed = static_cast<u32>(input_size_before - input_size_after);
        const u32 carried = std::min(consumed, state.carried_samples);
        state.carried_samples -= carried;
        state.current_sample_number += consumed - carried;
    }

    state.current_buffer_played = true;
    state.filters.ProcessFrame(current_frame);
}

void Source::Interpolate(std::size_t& frame_position) {
    switch (state.interpolation_mode) {
    case InterpolationMode::Polyphase:
        AudioInterp::Polyphase(state.interp_state, state.current_buffer, state.rate_step,
                               state.polyphase_table, current_frame, frame_position);
        break;
    case InterpolationMode::Linear:
        AudioInterp::Linear(state.interp_state, state.current_buffer, state.rate_step,
                            current_frame, frame_position);
        break;
    default:
        AudioInterp::None(state.interp_state, state.current_buffer, state.rate_step, current_frame,
                          frame_position);
        break;
    }
}

void Source::PlayStreamEnd(std::size_t& frame_position) {
    const AudioInterp::State interp_state = state.interp_state;
    state.current_buffer.resize(state.current_buffer.size() + 3);
    Interpolate(frame_position);
    state.current_buffer.clear();
    state.interp_state = interp_state;
}

bool Source::CurrentBufferFinished() const {
    return state.current_buffer.size() == state.carried_samples &&
           state.current_sample_number >= state.current_buffer_length;
}

u32 Source::RemainingSamples() const {
    return state.current_sample_number < state.current_buffer_length
               ? state.current_buffer_length - state.current_sample_number
               : 0;
}

bool Source::DequeueBuffer() {
    Buffer buf;
    const bool from_queue = !state.embedded_buffer_pending;
    if (state.embedded_buffer_pending) {
        buf = state.embedded_buffer;
        state.embedded_buffer_pending = false;
        state.carried_samples = 0;
        if (buf.has_play_position) {
            state.current_buffer.clear();
            state.current_sample_number = buf.play_position;
            state.interp_state = {};
        } else {
            // On hardware, without the play_position dirty bit the embedded buffer
            // continues from the position the previous buffer reached, as after a reset.
            const bool silent_sample = state.format != Format::ADPCM && ClearInterpolatorHistory();
            state.current_buffer.resize(silent_sample ? 1 : 0);
        }
    } else if (state.queue_filled & (1 << state.queue_next)) {
        // Samples of the previous buffer still in current_buffer play before this one.
        state.carried_samples = static_cast<u32>(state.current_buffer.size());
        buf = state.queue[state.queue_next];
        state.queue_filled &= static_cast<u8>(~(1 << state.queue_next));
        state.queue_next = static_cast<u8>((state.queue_next + 1) % state.queue.size());
        state.current_sample_number = 0;
    } else {
        return false;
    }

    state.current_buffer_played = false;
    state.current_buffer_physical_address = buf.physical_address;
    state.current_buffer_length = buf.length;
    state.current_buffer_is_looping = buf.is_looping;
    state.current_buffer_adpcm_dirty = buf.adpcm_dirty;
    state.current_buffer_from_queue = from_queue;
    state.current_buffer_adpcm_yn = buf.adpcm_yn;
    state.current_buffer_id = buf.buffer_id;
    state.buffer_update = from_queue;

    if (buf.adpcm_dirty) {
        state.adpcm_state.yn1 = static_cast<s16>(buf.adpcm_yn[0]);
        state.adpcm_state.yn2 = static_cast<s16>(buf.adpcm_yn[1]);
    }
    if (!from_queue || buf.adpcm_dirty) {
        LoadAdpcmHistory();
    }

    LOG_TRACE(Audio_DSP, "source_id={} buffer_id={} from_queue={} length={} start={}", source_id,
              buf.buffer_id, from_queue, buf.length, state.current_sample_number);
    return true;
}

void Source::RestartLoop() {
    state.current_sample_number = 0;
    if (state.format != Format::ADPCM) {
        return;
    }
    // On hardware, a looping queued buffer without adpcm_dirty keeps the decoder history across
    // passes. Any other looping buffer restarts from its own history, or from zero without one.
    if (state.current_buffer_from_queue && !state.current_buffer_adpcm_dirty) {
        return;
    }
    state.adpcm_state = {};
    if (state.current_buffer_adpcm_dirty) {
        state.adpcm_state.yn1 = static_cast<s16>(state.current_buffer_adpcm_yn[0]);
        state.adpcm_state.yn2 = static_cast<s16>(state.current_buffer_adpcm_yn[1]);
    }
    LoadAdpcmHistory();
}

void Source::LoadAdpcmHistory() {
    if (state.format != Format::ADPCM) {
        return;
    }
    // On hardware, the ADPCM history is also the history of the interpolator, so it plays
    // in place of the two last samples of the previous buffer or pass.
    state.interp_state.xn1.fill(state.adpcm_state.yn1);
    state.interp_state.xn2.fill(state.adpcm_state.yn2);
}

void Source::LoadNextAdpcmHistoryEarly() {
    // On hardware, the samples of a frame are all decoded before any is interpolated. When an
    // ADPCM buffer ends in the middle of a frame, the last two decoded samples are replaced by the
    // history of the next buffer (or loop) so that the outputs just before the buffer boundary are
    // the history.
    if (state.format != Format::ADPCM || state.current_buffer.size() < state.carried_samples + 2 ||
        state.current_sample_number + state.current_buffer.size() - state.carried_samples <
            state.current_buffer_length) {
        return;
    }
    std::array<u16, 2> yn = {};
    if (state.current_buffer_is_looping) {
        if (state.current_buffer_from_queue && !state.current_buffer_adpcm_dirty) {
            return;
        }
        if (state.current_buffer_adpcm_dirty) {
            yn = state.current_buffer_adpcm_yn;
        }
    } else if ((state.queue_filled & (1 << state.queue_next)) &&
               state.queue[state.queue_next].adpcm_dirty) {
        yn = state.queue[state.queue_next].adpcm_yn;
    } else {
        return;
    }
    const std::size_t size = state.current_buffer.size();
    state.current_buffer[size - 1].fill(static_cast<s16>(yn[0]));
    state.current_buffer[size - 2].fill(static_cast<s16>(yn[1]));
}

bool Source::ClearInterpolatorHistory() {
    // The firmware's history also holds the next input sample, which is cleared with it.
    ReadSamples(1);
    const bool moved_past = AudioInterp::ClearHistory(state.interp_state);
    if (state.current_buffer.empty()) {
        return false;
    }
    if (moved_past) {
        state.current_buffer.pop_front();
        if (state.carried_samples > 0) {
            state.carried_samples--;
        } else {
            state.current_sample_number++;
        }
        return false;
    }
    state.current_buffer.front() = {};
    return true;
}

void Source::ReadSamples(std::size_t needed) {
    // The firmware reads the buffer from memory as it plays, so applications can change the
    // samples that have not played yet.
    const std::size_t read_count = state.current_buffer.size();
    const u32 read_position =
        state.current_sample_number + static_cast<u32>(read_count - state.carried_samples);
    if (read_count >= needed || read_position >= state.current_buffer_length) {
        return;
    }
    const u32 count = static_cast<u32>(
        std::min<std::size_t>(needed - read_count, state.current_buffer_length - read_position));

    // This physical address masking occurs due to how the DSP DMA hardware is configured by the
    // firmware.
    const PAddr address = state.current_buffer_physical_address & 0xFFFFFFFC;
    // The format applies to the current buffer as soon as it changes.
    const unsigned num_channels = state.mono_or_stereo == MonoOrStereo::Stereo ? 2 : 1;

    const std::span<AudioInterp::Sample> samples = state.current_buffer.Append(count);
    const u8* memory = nullptr;
    switch (state.format) {
    case Format::PCM8:
        memory = memory_system->GetPhysicalPointer(address + read_position * num_channels);
        if (memory) {
            Codec::DecodePCM8(num_channels, memory, samples);
        }
        break;
    case Format::PCM16:
        memory = memory_system->GetPhysicalPointer(address + read_position * num_channels *
                                                                 static_cast<u32>(sizeof(s16)));
        if (memory) {
            Codec::DecodePCM16(num_channels, memory, samples);
        }
        break;
    case Format::ADPCM:
        DEBUG_ASSERT(num_channels == 1);
        // 8-byte frames of 14 samples
        memory = memory_system->GetPhysicalPointer(address + (read_position / 14) * 8);
        if (memory) {
            Codec::DecodeADPCM(memory, read_position % 14, samples, state.adpcm_coeffs,
                               state.adpcm_state);
        }
        break;
    default:
        UNIMPLEMENTED();
        break;
    }

    if (!memory) {
        LOG_WARNING(Audio_DSP,
                    "source_id={} buffer_id={} length={}: Invalid physical address {:#010x}",
                    source_id, state.current_buffer_id, state.current_buffer_length,
                    state.current_buffer_physical_address);
        state.current_buffer.clear();
        state.carried_samples = 0;
        state.current_sample_number = state.current_buffer_length;
        state.current_buffer_is_looping = false;
    }
}

SourceStatus::Status Source::GetCurrentStatus() {
    SourceStatus::Status ret;

    // Applications depend on the correct emulation of
    // current_buffer_id_dirty and current_buffer_id to synchronise
    // audio with video.
    ret.is_enabled = state.enabled;
    ret.current_buffer_id_dirty = state.buffer_update ? 1 : 0;
    state.buffer_update = false;
    ret.sync_count = state.sync_count;
    ret.buffer_position = state.current_buffer_played ? std::min(state.current_sample_number + 1,
                                                                 state.current_buffer_length)
                                                      : state.current_sample_number;
    ret.current_buffer_id = state.current_buffer_id;
    ret.last_buffer_id = state.last_buffer_id;

    return ret;
}

void Source::LoadLegacyState(const Legacy::Source& legacy) {
    Reset();
    const Legacy::SourceState& old = legacy.state;
    current_frame = legacy.current_frame;

    state.enabled = old.enabled;
    state.sync_count = old.sync_count;
    for (std::size_t mix = 0; mix < state.gain.size(); mix++) {
        std::transform(old.gain[mix].begin(), old.gain[mix].end(), state.gain[mix].begin(),
                       GainToFixed);
    }
    state.played_gain = state.gain;
    state.rate_step = AudioInterp::RateToStep(old.rate_multiplier);
    state.interpolation_mode = old.interpolation_mode;
    state.adpcm_coeffs = old.adpcm_coeffs;
    // Looping buffers reuse their own format on the next pass; otherwise use the source format.
    state.format = old.current_buffer_is_looping ? old.current_buffer_format : old.format;
    state.mono_or_stereo =
        old.current_buffer_is_looping ? old.current_buffer_mono_or_stereo : old.mono_or_stereo;

    // v1 decoded the entire buffer up front; copy over whatever samples remain.
    state.current_buffer_physical_address = old.current_buffer_physical_address;
    state.current_buffer_length = old.current_buffer_length;
    state.current_buffer_is_looping = old.current_buffer_is_looping;
    state.current_buffer_from_queue = true;
    state.current_buffer_id = old.current_buffer_id;
    state.current_sample_number = old.current_sample_number;
    state.current_buffer_played = old.current_sample_number > 0;
    state.buffer_update = old.buffer_update;
    const std::span<AudioInterp::Sample> samples =
        state.current_buffer.Append(old.current_buffer.size());
    std::copy(old.current_buffer.begin(), old.current_buffer.end(), samples.begin());
    // Seed ADPCM history for the following buffer from the last two decoded samples.
    if (!samples.empty()) {
        state.adpcm_state.yn1 = samples.back()[0];
    }
    if (samples.size() > 1) {
        state.adpcm_state.yn2 = samples[samples.size() - 2][0];
    }

    // v1 re-queued looping buffers after their first pass; skip those since current_buffer
    // now handles looping directly.
    auto queue = old.input_queue;
    std::size_t slot = 0;
    for (; !queue.empty(); queue.pop()) {
        const Legacy::Buffer& b = queue.top();
        if (b.has_played) {
            continue;
        }
        Buffer buffer{b.physical_address, b.length,    b.adpcm_yn, b.adpcm_dirty,
                      b.is_looping,       b.buffer_id, 0,          false};
        if (!b.from_queue) {
            buffer.play_position = b.play_position;
            buffer.has_play_position = true;
            state.embedded_buffer = buffer;
            state.embedded_buffer_pending = true;
        } else if (slot < state.queue.size()) {
            state.queue[slot] = buffer;
            state.queue_filled |= static_cast<u8>(1 << slot);
            slot++;
        }
    }
    state.queue_mask = state.queue_filled;
}

void Source::FinishLegacyLoad(const SourceConfiguration::Configuration& newer,
                              const SourceConfiguration::Configuration& older) {
    // Games write each setting once into the active region for that frame; check both.
    using C = SourceConfiguration::Configuration;
    C config = newer;
    config.dirty_raw = 0;
    if (config.filters_enabled == 0) {
        config.filters_enabled = older.filters_enabled;
        config.simple_filter = older.simple_filter;
        config.biquad_filter = older.biquad_filter;
    }
    if (config.filters_enabled != 0) {
        config.dirty_raw = config.dirty_raw | decltype(C::filters_enabled_dirty)::mask |
                           decltype(C::simple_filter_dirty)::mask |
                           decltype(C::biquad_filter_dirty)::mask;
    }
    if (config.polyphase_table == 0) {
        config.polyphase_table = older.polyphase_table;
    }
    config.interpolation_mode = state.interpolation_mode;
    config.interpolation_dirty.Assign(1);
    s16_le coeffs[16];
    std::copy(state.adpcm_coeffs.begin(), state.adpcm_coeffs.end(), coeffs);
    ParseConfig(config, coeffs);

    // Place queued buffers back into the shared-memory slots they came from.
    const std::size_t count = static_cast<std::size_t>(std::popcount(state.queue_filled));
    if (count == 0 || state.queue_next != 0) {
        return;
    }
    const auto slot_of = [&](const Buffer& buffer) -> std::optional<std::size_t> {
        for (const auto* config : {&newer, &older}) {
            for (std::size_t i = 0; i < state.queue.size(); i++) {
                const auto& b = config->buffers[i];
                if (b.buffer_id == buffer.buffer_id &&
                    static_cast<u32>(b.physical_address) == buffer.physical_address) {
                    return i;
                }
            }
        }
        return std::nullopt;
    };
    const auto first = slot_of(state.queue[0]);
    if (!first) {
        return;
    }
    std::array<Buffer, 4> queue{};
    u8 filled = 0;
    for (std::size_t i = 0; i < count; i++) {
        const std::size_t slot = (*first + i) % queue.size();
        if (slot_of(state.queue[i]) != slot) {
            return;
        }
        queue[slot] = state.queue[i];
        filled |= static_cast<u8>(1 << slot);
    }
    state.queue = queue;
    state.queue_filled = filled;
    state.queue_mask = filled;
    state.queue_next = static_cast<u8>(*first);
}

} // namespace AudioCore::HLE
