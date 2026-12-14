// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>

#include <boost/serialization/array.hpp>
#include <boost/serialization/base_object.hpp>
#include <boost/serialization/binary_object.hpp>
#include <boost/serialization/shared_ptr.hpp>
#include <boost/serialization/vector.hpp>
#include <boost/serialization/weak_ptr.hpp>
#include "audio_core/audio_types.h"
#include "audio_core/hle/aac_decoder.h"
#include "audio_core/hle/common.h"
#include "audio_core/hle/decoder.h"
#include "audio_core/hle/hle.h"
#include "audio_core/hle/legacy_state.h"
#include "audio_core/hle/mixers.h"
#include "audio_core/hle/shared_memory.h"
#include "audio_core/hle/source.h"
#include "audio_core/sink.h"
#include "common/archives.h"
#include "common/assert.h"
#include "common/common_types.h"
#include "common/hash.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/service/cfg/cfg_defaults.h"

using InterruptType = Service::DSP::InterruptType;

namespace AudioCore {

DspHle::DspHle(Core::System& system) : DspHle(system, system.Memory(), system.CoreTiming()) {}

template <class Archive>
void DspHle::serialize(Archive& ar, const unsigned int) {
    ar& boost::serialization::base_object<DspInterface>(*this);
    ar&* impl.get();
}
SERIALIZE_IMPL(DspHle)

// The value below is the "perfect" mathematical ratio of ARM11 cycles per audio frame, samples per
// frame * teaklite cycles per sample * 2 ARM11 cycles/teaklite cycle
// (160 * 4096 * 2) = (1310720)
//
// This value has been verified against a rough hardware test with hardware and LLE
static constexpr u64 audio_frame_ticks = samples_per_frame * 4096 * 2ull; ///< Units: ARM11 cycles

struct DspHle::Impl final {
public:
    explicit Impl(DspHle& parent, Memory::MemorySystem& memory, Core::Timing& timing);
    ~Impl();

    DspState GetDspState() const;

    u16 RecvData(u32 register_number);
    bool RecvDataIsReady(u32 register_number) const;
    std::vector<u8> PipeRead(DspPipe pipe_number, std::size_t length);
    std::size_t GetPipeReadableSize(DspPipe pipe_number) const;
    void PipeWrite(DspPipe pipe_number, std::span<const u8> buffer);

    void SetInterruptHandler(
        std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> handler);

    void SetSurroundFilters(const HLE::Surround::Filters& filters) {
        mixers.SetSurroundFilters(filters);
    }

    void LoadNextStateAsLegacy() {
        load_legacy_state = true;
    }

private:
    void Initialize();
    void Sleep();
    void Wakeup();
    void FinishPendingStop();

    void ResetPipes();
    void WriteU16(DspPipe pipe_number, u16 value);
    void AudioPipeWriteStructAddresses();

    std::size_t CurrentRegionIndex() const;
    HLE::SharedMemory& ReadRegion();
    HLE::SharedMemory& WriteRegion();

    StereoFrame16 GenerateCurrentFrame();
    bool Tick();
    void AudioTickCallback(s64 cycles_late);

    DspState dsp_state = DspState::Off;
    std::array<std::vector<u8>, num_dsp_pipe> pipe_data{};

    enum class PendingStop : u8 {
        None,
        Shutdown,
        Sleep,
    };

    // On hardware, the DSP firmware shuts down or enters sleep at its next audio frame and sets
    // reply register 0 after two (shutdown) or three (sleep) frames. We need to emulate this
    // timing due to races in some games such as NSMB2, where replying immediately causes a fatal
    // error when opening the home menu.
    PendingStop pending_stop = PendingStop::None;
    u32 reply_frames = 0;

public:
    HLE::DspMemory* dsp_memory;

private:
    std::array<HLE::Source, HLE::num_sources> sources{{
        HLE::Source(0),  HLE::Source(1),  HLE::Source(2),  HLE::Source(3),  HLE::Source(4),
        HLE::Source(5),  HLE::Source(6),  HLE::Source(7),  HLE::Source(8),  HLE::Source(9),
        HLE::Source(10), HLE::Source(11), HLE::Source(12), HLE::Source(13), HLE::Source(14),
        HLE::Source(15), HLE::Source(16), HLE::Source(17), HLE::Source(18), HLE::Source(19),
        HLE::Source(20), HLE::Source(21), HLE::Source(22), HLE::Source(23),
    }};
    HLE::Mixers mixers{};

    DspHle& parent;
    Core::Timing& core_timing;
    Core::TimingEventType* tick_event{};

    std::unique_ptr<HLE::DecoderBase> aac_decoder{};

    std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> interrupt_handler{};

    bool load_legacy_state = false;
    bool finish_legacy_load = false;
    /// Saved DSP memory from a v1 state taken while sleeping, restored on wakeup.
    std::unique_ptr<HLE::DspMemory> legacy_wake_memory;

    /// v1 states don't store surround filters. Use the defaults directly instead of reading
    /// the CFG service block, which would create a missing block and write to NAND.
    static HLE::Surround::Filters LegacySurroundFilters() {
        HLE::Surround::Filters filters{};
        const auto defaults =
            Service::CFG::GetDefaultConfigBlock(Service::CFG::_3dFiltersBlockID).data;
        std::copy_n(defaults.begin(), std::min(defaults.size(), filters.size()), filters.begin());
        return filters;
    }

    template <class Archive>
    void LoadLegacyState(Archive& ar) {
        auto legacy = std::make_unique<HLE::Legacy::Dsp>();
        legacy->Load(ar);
        dsp_state = legacy->dsp_state;
        pipe_data = legacy->pipe_data;
        pending_stop = legacy->sleep_pending ? PendingStop::Sleep : PendingStop::None;
        reply_frames = legacy->sleep_reply_frames;
        for (std::size_t i = 0; i < sources.size(); i++) {
            sources[i].LoadLegacyState(legacy->sources[i]);
        }
        mixers.SetSurroundFilters(LegacySurroundFilters());
        mixers.LoadLegacyState(legacy->mixers);
        finish_legacy_load = true;
        legacy_wake_memory.reset();
        if (dsp_state == DspState::Sleeping) {
            legacy_wake_memory = std::make_unique<HLE::DspMemory>(legacy->backup_dsp_memory);
        }
    }

    template <class Archive>
    void serialize(Archive& ar, const unsigned int) {
        if constexpr (Archive::is_loading::value) {
            if (load_legacy_state) {
                load_legacy_state = false;
                LoadLegacyState(ar);
                return;
            }
        }
        ar & dsp_state;
        ar & pipe_data;
        ar & pending_stop;
        ar & reply_frames;
        ar & sources;
        ar & mixers;
        // interrupt_handler is reregistered when loading state from DSP_DSP
    }
    friend class boost::serialization::access;
};

DspHle::Impl::Impl(DspHle& parent_, Memory::MemorySystem& memory, Core::Timing& timing)
    : parent(parent_), core_timing(timing) {
    dsp_memory = reinterpret_cast<HLE::DspMemory*>(memory.GetDspMemory(0));
    dsp_memory->raw_memory.fill(0);

    for (auto& source : sources) {
        source.SetMemory(memory);
    }

    aac_decoder = std::make_unique<HLE::AACDecoder>(memory);
    tick_event =
        core_timing.RegisterEvent("AudioCore::DspHle::tick_event", [this](u64, s64 cycles_late) {
            this->AudioTickCallback(cycles_late);
        });
    core_timing.ScheduleEvent(audio_frame_ticks, tick_event);
}

DspHle::Impl::~Impl() {
    core_timing.UnscheduleEvent(tick_event, 0);
}

DspState DspHle::Impl::GetDspState() const {
    return dsp_state;
}

u16 DspHle::Impl::RecvData(u32 register_number) {
    ASSERT_MSG(register_number == 0, "Unknown register_number {}", register_number);

    // Application reads this after requesting DSP shutdown, to verify the DSP has indeed shutdown
    // or slept. While a shutdown or sleep is in progress it returns the value the reply will have.
    if (pending_stop != PendingStop::None || reply_frames > 0) {
        return 1;
    }

    switch (GetDspState()) {
    case AudioCore::DspState::On:
        return 0;
    case AudioCore::DspState::Off:
    case AudioCore::DspState::Sleeping:
        return 1;
    default:
        UNREACHABLE();
        break;
    }
}

bool DspHle::Impl::RecvDataIsReady(u32 register_number) const {
    ASSERT_MSG(register_number == 0, "Unknown register_number {}", register_number);
    return pending_stop == PendingStop::None && reply_frames == 0;
}

std::vector<u8> DspHle::Impl::PipeRead(DspPipe pipe_number, std::size_t length) {
    const std::size_t pipe_index = static_cast<std::size_t>(pipe_number);

    if (pipe_index >= num_dsp_pipe) {
        LOG_ERROR(Audio_DSP, "pipe_number = {} invalid", pipe_index);
        return {};
    }

    if (length > UINT16_MAX) { // Can only read at most UINT16_MAX from the pipe
        LOG_ERROR(Audio_DSP, "length of {} greater than max of {}", length, UINT16_MAX);
        return {};
    }

    std::vector<u8>& data = pipe_data[pipe_index];

    if (length > data.size()) {
        LOG_WARNING(
            Audio_DSP,
            "pipe_number = {} is out of data, application requested read of {} but {} remain",
            pipe_index, length, data.size());
        length = static_cast<u32>(data.size());
    }

    if (length == 0)
        return {};

    std::vector<u8> ret(data.begin(), data.begin() + length);
    data.erase(data.begin(), data.begin() + length);
    return ret;
}

size_t DspHle::Impl::GetPipeReadableSize(DspPipe pipe_number) const {
    const std::size_t pipe_index = static_cast<std::size_t>(pipe_number);

    if (pipe_index >= num_dsp_pipe) {
        LOG_ERROR(Audio_DSP, "pipe_number = {} invalid", pipe_index);
        return 0;
    }

    return pipe_data[pipe_index].size();
}

void DspHle::Impl::PipeWrite(DspPipe pipe_number, std::span<const u8> buffer) {
    switch (pipe_number) {
    case DspPipe::Audio: {
        if (buffer.size() != 4) {
            LOG_ERROR(Audio_DSP, "DspPipe::Audio: Unexpected buffer length {} was written",
                      buffer.size());
            return;
        }

        enum class StateChange {
            Initialize = 0,
            Shutdown = 1,
            Wakeup = 2,
            Sleep = 3,
        };

        FinishPendingStop();
        reply_frames = 0;

        switch (static_cast<StateChange>(buffer[0])) {
        case StateChange::Initialize:
            LOG_INFO(Audio_DSP, "Application has requested initialization of DSP hardware");
            Initialize();
            AudioPipeWriteStructAddresses();
            dsp_state = DspState::On;
            break;
        case StateChange::Shutdown:
            LOG_INFO(Audio_DSP, "Application has requested shutdown of DSP hardware");
            pending_stop = PendingStop::Shutdown;
            break;
        case StateChange::Wakeup:
            LOG_INFO(Audio_DSP, "Application has requested wakeup of DSP hardware");
            Wakeup();
            AudioPipeWriteStructAddresses();
            dsp_state = DspState::On;
            break;
        case StateChange::Sleep:
            LOG_INFO(Audio_DSP, "Application has requested sleep of DSP hardware");
            pending_stop = PendingStop::Sleep;
            break;
        default:
            LOG_ERROR(Audio_DSP,
                      "Application has requested unknown state transition of DSP hardware {}",
                      buffer[0]);
            dsp_state = DspState::Off;
            break;
        }

        return;
    }
    case DspPipe::Binary: {
        // TODO(B3N30): Make this async, and signal the interrupt
        HLE::BinaryMessage request{};
        if (sizeof(request) != buffer.size()) {
            LOG_CRITICAL(Audio_DSP, "got binary pipe with wrong size {}", buffer.size());
            UNIMPLEMENTED();
            return;
        }
        std::memcpy(&request, buffer.data(), buffer.size());
        if (request.header.codec != HLE::DecoderCodec::DecodeAAC) {
            LOG_CRITICAL(Audio_DSP, "got unknown codec {}", static_cast<u16>(request.header.codec));
            UNIMPLEMENTED();
            return;
        }
        const HLE::BinaryMessage response = aac_decoder->ProcessRequest(request);
        pipe_data[static_cast<u32>(pipe_number)].resize(sizeof(response));
        std::memcpy(pipe_data[static_cast<u32>(pipe_number)].data(), &response, sizeof(response));

        interrupt_handler(InterruptType::Pipe, DspPipe::Binary);
        break;
    }
    default:
        LOG_CRITICAL(Audio_DSP, "pipe_number = {} unimplemented",
                     static_cast<std::size_t>(pipe_number));
        UNIMPLEMENTED();
        return;
    }
}

void DspHle::Impl::SetInterruptHandler(
    std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> handler) {
    interrupt_handler = handler;
}

void DspHle::Impl::Initialize() {
    // TODO(PabloMK7): This is NOT the right way to do this,
    // but it is close enough. This makes sure the DSP state
    // is clean and consistent every time the HW is initialized,
    // but what is exactly reset needs to be figured out.
    dsp_memory->raw_memory.fill(0);
    mixers.Reset();
    for (auto& s : sources) {
        s.Reset();
    }
    aac_decoder->Reset();
    ResetPipes();
}

void DspHle::Impl::Sleep() {
    // On hardware, the firmware copies its state over region 0 from dsp_status on. Applications
    // keep a copy of it while the DSP sleeps and put it back before the wakeup.
    HLE::DspSleepState sleep_state{};
    const HLE::SharedMemory& last_frame = WriteRegion();
    for (std::size_t i = 0; i < HLE::num_sources; i++) {
        sources[i].SaveSleepState(sleep_state.sources[i]);
        sleep_state.statuses[i] = last_frame.source_statuses.status[i];
    }
    mixers.SaveSleepState(sleep_state);
    std::memcpy(&dsp_memory->region_0.dsp_status, &sleep_state, sizeof(sleep_state));
}

void DspHle::Impl::FinishPendingStop() {
    switch (pending_stop) {
    case PendingStop::None:
        return;
    case PendingStop::Shutdown:
        dsp_state = DspState::Off;
        break;
    case PendingStop::Sleep:
        Sleep();
        dsp_state = DspState::Sleeping;
        break;
    }
    pending_stop = PendingStop::None;
}

void DspHle::Impl::Wakeup() {
    if (legacy_wake_memory) {
        // v1 states saved while sleeping stored a full backup of DSP memory instead of
        // DspSleepState, so restore raw memory directly and keep the converted sources/mixers.
        dsp_memory->raw_memory = legacy_wake_memory->raw_memory;
        legacy_wake_memory.reset();
        aac_decoder->Reset();
        ResetPipes();
        return;
    }
    HLE::DspSleepState sleep_state;
    std::memcpy(&sleep_state, &dsp_memory->region_0.dsp_status, sizeof(sleep_state));
    // The firmware clears these structures of both regions, as on initialize.
    const auto clear = [](auto& object) { std::memset(&object, 0, sizeof(object)); };
    for (HLE::SharedMemory* region : {&dsp_memory->region_0, &dsp_memory->region_1}) {
        clear(region->dsp_configuration);
        clear(region->dsp_status);
        clear(region->source_configurations);
        clear(region->source_statuses);
        clear(region->adpcm_coefficients);
        clear(region->final_samples);
        clear(region->intermediate_mix_samples);
        clear(region->dsp_debug);
    }
    mixers.RestoreSleepState(sleep_state);
    for (std::size_t i = 0; i < HLE::num_sources; i++) {
        sources[i].RestoreSleepState(sleep_state.sources[i], sleep_state.statuses[i]);
    }
    aac_decoder->Reset();
    ResetPipes();
}

void DspHle::Impl::ResetPipes() {
    for (auto& data : pipe_data) {
        data.clear();
    }
}

void DspHle::Impl::WriteU16(DspPipe pipe_number, u16 value) {
    const std::size_t pipe_index = static_cast<std::size_t>(pipe_number);

    std::vector<u8>& data = pipe_data.at(pipe_index);
    // Little endian
    data.emplace_back(value & 0xFF);
    data.emplace_back(value >> 8);
}

void DspHle::Impl::AudioPipeWriteStructAddresses() {
    // These struct addresses are DSP dram addresses.
    // See also: DSP_DSP::ConvertProcessAddressFromDspDram
    static const std::array<u16, 15> struct_addresses = {
        0x8000 + offsetof(HLE::SharedMemory, frame_counter) / 2,
        0x8000 + offsetof(HLE::SharedMemory, source_configurations) / 2,
        0x8000 + offsetof(HLE::SharedMemory, source_statuses) / 2,
        0x8000 + offsetof(HLE::SharedMemory, adpcm_coefficients) / 2,
        0x8000 + offsetof(HLE::SharedMemory, dsp_configuration) / 2,
        0x8000 + offsetof(HLE::SharedMemory, dsp_status) / 2,
        0x8000 + offsetof(HLE::SharedMemory, final_samples) / 2,
        0x8000 + offsetof(HLE::SharedMemory, intermediate_mix_samples) / 2,
        0x8000 + offsetof(HLE::SharedMemory, compressor) / 2,
        0x8000 + offsetof(HLE::SharedMemory, dsp_debug) / 2,
        0x8000 + offsetof(HLE::SharedMemory, surround_special_filter) / 2,
        0x8000 + offsetof(HLE::SharedMemory, surround_speaker_fir) / 2,
        0x8000 + offsetof(HLE::SharedMemory, surround_headphone_fir) / 2,
        0x8000 + offsetof(HLE::SharedMemory, surround_speaker_iir) / 2,
        0x8000 + offsetof(HLE::SharedMemory, surround_headphone_iir) / 2,
    };

    // Begin with a u16 denoting the number of structs.
    WriteU16(DspPipe::Audio, static_cast<u16>(struct_addresses.size()));
    // Then write the struct addresses.
    for (u16 addr : struct_addresses) {
        WriteU16(DspPipe::Audio, addr);
    }
    // Signal that we have data on this pipe.
    interrupt_handler(InterruptType::Pipe, DspPipe::Audio);
}

size_t DspHle::Impl::CurrentRegionIndex() const {
    // The region with the higher frame counter is chosen unless there is wraparound.
    // This function only returns a 0 or 1.
    const u16 frame_counter_0 = dsp_memory->region_0.frame_counter;
    const u16 frame_counter_1 = dsp_memory->region_1.frame_counter;

    if (frame_counter_0 == 0xFFFFu && frame_counter_1 != 0xFFFEu) {
        // Wraparound has occurred.
        return 1;
    }

    if (frame_counter_1 == 0xFFFFu && frame_counter_0 != 0xFFFEu) {
        // Wraparound has occurred.
        return 0;
    }

    return (frame_counter_0 > frame_counter_1) ? 0 : 1;
}

HLE::SharedMemory& DspHle::Impl::ReadRegion() {
    return CurrentRegionIndex() == 0 ? dsp_memory->region_0 : dsp_memory->region_1;
}

HLE::SharedMemory& DspHle::Impl::WriteRegion() {
    return CurrentRegionIndex() != 0 ? dsp_memory->region_0 : dsp_memory->region_1;
}

StereoFrame16 DspHle::Impl::GenerateCurrentFrame() {
    HLE::SharedMemory& read = ReadRegion();
    HLE::SharedMemory& write = WriteRegion();

    HLE::IntermediateMixes intermediate_mixes;

    if (finish_legacy_load) {
        finish_legacy_load = false;
        for (std::size_t i = 0; i < HLE::num_sources; i++) {
            sources[i].FinishLegacyLoad(read.source_configurations.config[i],
                                        write.source_configurations.config[i]);
        }
        mixers.FinishLegacyLoad(read, write);
    }

    // Generate intermediate mixes
    for (std::size_t i = 0; i < HLE::num_sources; i++) {
        write.source_statuses.status[i] =
            sources[i].Tick(read.source_configurations.config[i], read.adpcm_coefficients.coeff[i],
                            intermediate_mixes);
    }

    // Generate final mix
    write.dsp_status = mixers.Tick(read, write.intermediate_mix_samples, intermediate_mixes);

    StereoFrame16 output_frame = mixers.GetOutput();

    // Write current output frame to the shared memory region
    for (std::size_t samplei = 0; samplei < output_frame.size(); samplei++) {
        for (std::size_t channeli = 0; channeli < output_frame[0].size(); channeli++) {
            write.final_samples.pcm16[samplei][channeli] = s16_le(output_frame[samplei][channeli]);
        }
    }

    return output_frame;
}

bool DspHle::Impl::Tick() {
    bool is_on = GetDspState() == DspState::On;

    if (is_on) {
        StereoFrame16 current_frame = {};

        // TODO: Check dsp::DSP semaphore (which indicates emulated application has finished writing
        // to shared memory region)
        current_frame = GenerateCurrentFrame();

        parent.OutputFrame(std::move(current_frame));
    }

    return is_on;
}

void DspHle::Impl::AudioTickCallback(s64 cycles_late) {
    if (reply_frames > 0 && --reply_frames == 0) {
        interrupt_handler(InterruptType::Zero, DspPipe::Debug);
    }

    if (Tick()) {
        // TODO(merry): Signal all the other interrupts as appropriate.
        interrupt_handler(InterruptType::Pipe, DspPipe::Audio);
    }

    if (pending_stop != PendingStop::None) {
        reply_frames = pending_stop == PendingStop::Shutdown ? 2 : 3;
        FinishPendingStop();
    }

    // Reschedule recurrent event
    const double time_scale =
        Settings::values.enable_realtime_audio
            ? std::max(0.01, // Arbitrary small value to prevent time_scale from approaching zero
                       Core::System::GetInstance().GetStableFrameTimeScale())
            : 1.0;
    s64 adjusted_ticks = static_cast<s64>(audio_frame_ticks / time_scale - cycles_late);
    core_timing.ScheduleEvent(adjusted_ticks, tick_event);
}

DspHle::DspHle(Core::System& system, Memory::MemorySystem& memory, Core::Timing& timing)
    : DspInterface(system), impl(std::make_unique<Impl>(*this, memory, timing)) {}
DspHle::~DspHle() = default;

u16 DspHle::RecvData(u32 register_number) {
    return impl->RecvData(register_number);
}

bool DspHle::RecvDataIsReady(u32 register_number) const {
    return impl->RecvDataIsReady(register_number);
}

void DspHle::SendData(u32 register_number, u16 value) {
    // Do nothing in HLE
}

bool DspHle::SendDataIsEmpty(u32 register_number) const {
    return true;
}

void DspHle::SetSemaphore(u16 semaphore_value) {
    // Do nothing in HLE
}

std::vector<u8> DspHle::PipeRead(DspPipe pipe_number, std::size_t length) {
    return impl->PipeRead(pipe_number, length);
}

size_t DspHle::GetPipeReadableSize(DspPipe pipe_number) const {
    return impl->GetPipeReadableSize(pipe_number);
}

void DspHle::PipeWrite(DspPipe pipe_number, std::span<const u8> buffer) {
    impl->PipeWrite(pipe_number, buffer);
}

void DspHle::SetInterruptHandler(
    std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> handler) {
    impl->SetInterruptHandler(handler);
};

void DspHle::LoadComponent(std::span<const u8> component_data, std::span<const u8, 0x214> filters) {
    HLE::Surround::Filters surround_filters;
    std::ranges::copy(filters, surround_filters.begin());
    impl->SetSurroundFilters(surround_filters);

    // HLE doesn't need DSP program. Only log some info here
    LOG_INFO(Service_DSP, "Firmware hash: {:#018x}",
             Common::ComputeHash64<Common::HashAlgo64::CityHash>(component_data.data(),
                                                                 component_data.size()));
    // Some versions of the firmware have the location of DSP structures listed here.
    if (component_data.size() > 0x37C) {
        LOG_INFO(
            Service_DSP, "Structures hash: {:#018x}",
            Common::ComputeHash64<Common::HashAlgo64::CityHash>(component_data.data() + 0x340, 60));
    }
}

void DspHle::LoadNextStateAsLegacy() {
    impl->LoadNextStateAsLegacy();
}

void DspHle::UnloadComponent() {
    // Do nothing
}

} // namespace AudioCore
