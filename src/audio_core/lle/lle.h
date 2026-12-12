// Copyright 2018-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <span>
#include "audio_core/dsp_interface.h"

namespace Core {
class Timing;
}

namespace Memory {
class MemorySystem;
}

namespace AudioCore {

class DspLle final : public DspInterface {
public:
    explicit DspLle(Core::System& system, bool multithread, bool use_jit = false);
    explicit DspLle(Core::System& system, Memory::MemorySystem& memory, Core::Timing& timing,
                    bool multithread, bool use_jit = false);
    ~DspLle() override;

    /// Whether the DSP JIT is available on this build and host CPU.
    static bool IsJitSupported();

    u16 RecvData(u32 register_number) override;
    bool RecvDataIsReady(u32 register_number) const override;
    void SendData(u32 register_number, u16 value) override;
    bool SendDataIsEmpty(u32 register_number) const override;
    void SetSemaphore(u16 semaphore_value) override;
    std::vector<u8> PipeRead(DspPipe pipe_number, std::size_t length) override;
    std::size_t GetPipeReadableSize(DspPipe pipe_number) const override;
    void PipeWrite(DspPipe pipe_number, std::span<const u8> buffer) override;

    void SetInterruptHandler(
        std::function<void(Service::DSP::InterruptType type, DspPipe pipe)> handler) override;

    void LoadComponent(std::span<const u8> buffer, std::span<const u8, 0x214> filters) override;
    void UnloadComponent() override;

private:
    Core::System& system;
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace AudioCore
