// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <boost/serialization/shared_ptr.hpp>
#include "common/alignment.h"
#include "common/archives.h"
#include "common/memory_ref.h"
#include "core/core.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/handle_table.h"
#include "core/hle/kernel/ipc.h"
#include "core/hle/kernel/ipc_debugger/recorder.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/memory.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/thread.h"
#include "core/memory.h"

SERIALIZE_EXPORT_IMPL(Kernel::MappedBufferContext)

namespace Kernel {

namespace {

/// Unmaps a mapped buffer and its guard pages from the process it was mapped into.
void UnmapBuffer(Process& process, const MappedBufferContext& context) {
    const VAddr start = Common::AlignDown(context.target_address, Memory::CITRA_PAGE_SIZE) -
                        Memory::CITRA_PAGE_SIZE;
    const u32 size = static_cast<u32>(context.buffer->GetSize());
    const VAddr end = start + size - Memory::CITRA_PAGE_SIZE;

    ASSERT(process.vm_manager.FindVMA(start)->second.meminfo_state == MemoryState::Reserved &&
           process.vm_manager.FindVMA(end)->second.meminfo_state == MemoryState::Reserved);
    const Result result = process.vm_manager.UnmapRange(start, size);
    ASSERT(result == ResultSuccess);
}

} // namespace

Result TranslateCommandBuffer(Kernel::KernelSystem& kernel, Memory::MemorySystem& memory,
                              std::shared_ptr<Thread> src_thread,
                              std::shared_ptr<Thread> dst_thread, VAddr src_address,
                              VAddr dst_address,
                              std::vector<MappedBufferContext>& mapped_buffer_context, bool reply) {
    auto src_process = src_thread->owner_process.lock();
    auto dst_process = dst_thread->owner_process.lock();
    ASSERT(src_process && dst_process);

    IPC::Header header;
    // TODO(Subv): Replace by Memory::Read32 when possible.
    memory.ReadBlock(*src_process, src_address, &header.raw, sizeof(header.raw));

    std::size_t untranslated_size = 1u + header.normal_params_size;
    std::size_t command_size = untranslated_size + header.translate_params_size;

    // Note: The real kernel does not check that the command length fits into the IPC buffer area.
    ASSERT(command_size <= IPC::COMMAND_BUFFER_LENGTH);

    std::array<u32, IPC::COMMAND_BUFFER_LENGTH> cmd_buf;
    memory.ReadBlock(*src_process, src_address, cmd_buf.data(), command_size * sizeof(u32));

    const bool should_record = kernel.GetIPCRecorder().IsEnabled();

    std::vector<u32> untranslated_cmdbuf;
    if (should_record) {
        untranslated_cmdbuf = std::vector<u32>{cmd_buf.begin(), cmd_buf.begin() + command_size};
    }

    // The contexts belong to the request being handled. On hardware the Nth mapped buffer of the
    // reply is paired with the Nth mapped buffer of the request.
    if (!reply) {
        mapped_buffer_context.clear();
    }
    std::size_t next_buffer = 0;

    std::size_t i = untranslated_size;
    while (i < command_size) {
        u32 descriptor = cmd_buf[i];
        i += 1;

        switch (IPC::GetDescriptorType(descriptor)) {
        case IPC::DescriptorType::CopyHandle:
        case IPC::DescriptorType::MoveHandle: {
            u32 num_handles = IPC::HandleNumberFromDesc(descriptor);
            // Note: The real kernel does not check that the number of handles fits into the command
            // buffer before writing them, only after finishing.
            if (i + num_handles > command_size) {
                return Result(ErrCodes::CommandTooLarge, ErrorModule::OS,
                              ErrorSummary::InvalidState, ErrorLevel::Status);
            }

            for (u32 j = 0; j < num_handles; ++j) {
                Handle handle = cmd_buf[i];
                std::shared_ptr<Object> object = nullptr;
                // Perform pseudo-handle detection here because by the time this function is called,
                // the current thread and process are no longer the ones which created this IPC
                // request, but the ones that are handling it.
                if (handle == CurrentThread) {
                    object = src_thread;
                } else if (handle == CurrentProcess) {
                    object = src_process;
                } else if (handle != 0) {
                    object = src_process->handle_table.GetGeneric(handle);
                }

                // The real kernel sets invalid translated handles to 0 in the target command
                // buffer, and handles it cannot add to the handle table (when it's full).
                if (object == nullptr ||
                    dst_process->handle_table.Create(std::addressof(cmd_buf[i]), std::move(object))
                        .IsError()) {
                    cmd_buf[i++] = 0;
                    continue;
                }
                i++;

                // A moved handle is only closed once it is in the target's table.
                if (descriptor == IPC::DescriptorType::MoveHandle && handle != CurrentThread &&
                    handle != CurrentProcess) {
                    src_process->handle_table.Close(handle);
                }
            }
            break;
        }
        case IPC::DescriptorType::CallingPid: {
            cmd_buf[i++] = src_process->process_id;
            break;
        }
        case IPC::DescriptorType::StaticBuffer: {
            IPC::StaticBufferDescInfo bufferInfo{descriptor};
            VAddr static_buffer_src_address = cmd_buf[i];

            std::vector<u8> data(bufferInfo.size);
            memory.ReadBlock(*src_process, static_buffer_src_address, data.data(), data.size());

            // Grab the address that the target thread set up to receive the response static buffer
            // and write our data there. The static buffers area is located right after the command
            // buffer area.
            struct StaticBuffer {
                IPC::StaticBufferDescInfo descriptor;
                VAddr address;
            };

            static_assert(sizeof(StaticBuffer) == 8, "StaticBuffer struct has incorrect size.");

            StaticBuffer target_buffer;

            u32 static_buffer_offset = IPC::COMMAND_BUFFER_LENGTH * sizeof(u32) +
                                       sizeof(StaticBuffer) * bufferInfo.buffer_id;
            memory.ReadBlock(*dst_process, dst_address + static_buffer_offset, &target_buffer,
                             sizeof(target_buffer));

            // Note: The real kernel doesn't seem to have any error recovery mechanisms for this
            // case.
            ASSERT_MSG(target_buffer.descriptor.size >= data.size(),
                       "Static buffer data is too big");

            memory.WriteBlock(*dst_process, target_buffer.address, data.data(), data.size());

            cmd_buf[i++] = target_buffer.address;
            break;
        }
        case IPC::DescriptorType::MappedBuffer: {
            IPC::MappedBufferDescInfo descInfo{descriptor};
            VAddr source_address = cmd_buf[i];

            u32 size = static_cast<u32>(descInfo.size);
            IPC::MappedBufferPermissions permissions = descInfo.perms;

            VAddr page_start = Common::AlignDown(source_address, Memory::CITRA_PAGE_SIZE);
            u32 page_offset = source_address - page_start;
            u32 num_pages = Common::AlignUp(page_offset + size, Memory::CITRA_PAGE_SIZE) >>
                            Memory::CITRA_PAGE_BITS;

            if (reply) {
                // The hardware kernel panics when the request has fewer mapped buffers.
                if (next_buffer >= mapped_buffer_context.size()) {
                    LOG_ERROR(Kernel, "Reply has more mapped buffers than the request");
                    i += 1;
                    break;
                }
                const MappedBufferContext& context = mapped_buffer_context[next_buffer++];

                // A buffer with size 0 in the reply gives stays mapped, as on hardware.
                if (size != 0 && context.size != 0) {
                    if (permissions != IPC::MappedBufferPermissions::R) {
                        // Copy the modified buffer back into the target process
                        // NOTE: As this is a reply the "source" is the destination and the
                        //       "target" is the source.
                        memory.CopyBlock(*dst_process, *src_process, context.source_address,
                                         context.target_address, context.size);
                    }
                    UnmapBuffer(*src_process, context);
                }

                i += 1;
                break;
            }

            // Skip when the size is zero and num_pages == 0
            if (size == 0) {
                mapped_buffer_context.push_back({permissions, 0, source_address, 0, nullptr});
                cmd_buf[i++] = 0;
                break;
            }
            ASSERT(num_pages >= 1);

            VAddr target_address = 0;

            // TODO(Subv): Perform permission checks.

            // Create a buffer which contains the mapped buffer and two additional guard pages.
            std::shared_ptr<BackingMem> buffer =
                std::make_shared<BufferMem>((num_pages + 2) * Memory::CITRA_PAGE_SIZE);
            memory.ReadBlock(*src_process, source_address,
                             buffer->GetPtr() + Memory::CITRA_PAGE_SIZE + page_offset, size);

            // Map the guard pages and mapped pages at once.
            auto target_address_result = dst_process->vm_manager.MapBackingMemoryToBase(
                Memory::IPC_MAPPING_VADDR, Memory::IPC_MAPPING_SIZE, buffer,
                static_cast<u32>(buffer->GetSize()), Kernel::MemoryState::Shared);

            ASSERT_MSG(target_address_result.Succeeded(), "Failed to map target address");
            target_address = target_address_result.Unwrap();

            // Change the permissions and state of the guard pages.
            const VAddr low_guard_address = target_address;
            const VAddr high_guard_address =
                low_guard_address + static_cast<VAddr>(buffer->GetSize()) - Memory::CITRA_PAGE_SIZE;
            ASSERT(dst_process->vm_manager.ChangeMemoryState(
                       low_guard_address, Memory::CITRA_PAGE_SIZE, Kernel::MemoryState::Shared,
                       Kernel::VMAPermission::ReadWrite, Kernel::MemoryState::Reserved,
                       Kernel::VMAPermission::None) == ResultSuccess);
            ASSERT(dst_process->vm_manager.ChangeMemoryState(
                       high_guard_address, Memory::CITRA_PAGE_SIZE, Kernel::MemoryState::Shared,
                       Kernel::VMAPermission::ReadWrite, Kernel::MemoryState::Reserved,
                       Kernel::VMAPermission::None) == ResultSuccess);

            // Get proper mapped buffer address and store it in the cmd buffer.
            target_address += Memory::CITRA_PAGE_SIZE;
            cmd_buf[i++] = target_address + page_offset;

            mapped_buffer_context.push_back({permissions, size, source_address,
                                             target_address + page_offset, std::move(buffer)});

            break;
        }
        case IPC::DescriptorType::PXIBuffer:
            // The kernel gives Process9 a list of physical pages for these, which is not emulated.
            LOG_ERROR(Kernel, "PXI buffer descriptor {:#010X} is not translated", descriptor);
            cmd_buf[i++] = 0;
            break;
        default:
            UNIMPLEMENTED_MSG("Unsupported handle translation: {:#010X}", descriptor);
        }
    }

    if (reply) {
        // Buffers that the reply leaves out stay mapped in the server, as on hardware.
        mapped_buffer_context.clear();
    }

    if (should_record) {
        std::vector<u32> translated_cmdbuf{cmd_buf.begin(), cmd_buf.begin() + command_size};
        if (reply) {
            kernel.GetIPCRecorder().SetReplyInfo(dst_thread, std::move(untranslated_cmdbuf),
                                                 std::move(translated_cmdbuf));
        } else {
            kernel.GetIPCRecorder().SetRequestInfo(src_thread, std::move(untranslated_cmdbuf),
                                                   std::move(translated_cmdbuf), dst_thread);
        }
    }

    memory.WriteBlock(*dst_process, dst_address, cmd_buf.data(), command_size * sizeof(u32));

    return ResultSuccess;
}

void UnmapReplyBuffers(Memory::MemorySystem& memory, Thread& thread,
                       std::vector<MappedBufferContext>& mapped_buffer_context) {
    auto process = thread.owner_process.lock();
    ASSERT(process);

    std::array<u32, IPC::COMMAND_BUFFER_LENGTH> cmd_buf;
    memory.ReadBlock(*process, thread.GetCommandBufferAddress(), cmd_buf.data(), sizeof(cmd_buf));
    const IPC::Header header{cmd_buf[0]};
    const std::size_t command_size = std::min<std::size_t>(
        1 + header.normal_params_size + header.translate_params_size, cmd_buf.size());

    std::size_t next_buffer = 0;
    std::size_t i = 1 + header.normal_params_size;
    while (i < command_size) {
        const u32 descriptor = cmd_buf[i];
        switch (IPC::GetDescriptorType(descriptor)) {
        case IPC::DescriptorType::CopyHandle:
        case IPC::DescriptorType::MoveHandle:
            i += 1 + IPC::HandleNumberFromDesc(descriptor);
            break;
        case IPC::DescriptorType::MappedBuffer: {
            const IPC::MappedBufferDescInfo desc{descriptor};
            if (next_buffer < mapped_buffer_context.size()) {
                const MappedBufferContext& context = mapped_buffer_context[next_buffer++];
                if (desc.size != 0 && context.size != 0) {
                    UnmapBuffer(*process, context);
                }
            }
            i += 2;
            break;
        }
        default:
            i += 2;
            break;
        }
    }

    mapped_buffer_context.clear();
}

template <class Archive>
void MappedBufferContext::serialize(Archive& ar, const unsigned int) {
    ar & permissions;
    ar & size;
    ar & source_address;
    ar & target_address;
    ar & buffer;
}
SERIALIZE_IMPL(MappedBufferContext)

} // namespace Kernel
