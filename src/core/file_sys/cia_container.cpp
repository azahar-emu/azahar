// Copyright 2017-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <cryptopp/sha.h>
#include "common/alignment.h"
#include "common/file_derived.h"
#include "common/file_util.h"
#include "common/logging/log.h"
#include "core/file_sys/cia_container.h"
#include "core/file_sys/file_backend.h"
#include "core/loader/loader.h"

namespace FileSys {

Loader::ResultStatus CIAContainer::Load(const FileBackend& backend) {
    std::vector<u8> header_data(sizeof(CIAHeader));

    // Load the CIA Header
    ResultVal<std::size_t> read_result = backend.Read(0, sizeof(CIAHeader), header_data.data());
    if (read_result.Failed() || *read_result != sizeof(CIAHeader))
        return Loader::ResultStatus::Error;

    Loader::ResultStatus result = LoadHeader(header_data);
    if (result != Loader::ResultStatus::Success)
        return result;

    // Load Ticket
    std::vector<u8> ticket_data(cia_header.tik_size);
    read_result = backend.Read(GetTicketOffset(), cia_header.tik_size, ticket_data.data());
    if (read_result.Failed() || *read_result != cia_header.tik_size)
        return Loader::ResultStatus::Error;

    result = LoadTicket(ticket_data);
    if (result != Loader::ResultStatus::Success)
        return result;

    // Load Title Metadata
    std::vector<u8> tmd_data(cia_header.tmd_size);
    read_result = backend.Read(GetTitleMetadataOffset(), cia_header.tmd_size, tmd_data.data());
    if (read_result.Failed() || *read_result != cia_header.tmd_size)
        return Loader::ResultStatus::Error;

    result = LoadTitleMetadata(tmd_data);
    if (result != Loader::ResultStatus::Success)
        return result;

    // Load CIA Metadata
    if (cia_header.meta_size) {
        std::vector<u8> meta_data(sizeof(Metadata));
        read_result = backend.Read(GetMetadataOffset(), sizeof(Metadata), meta_data.data());
        if (read_result.Failed() || *read_result != sizeof(Metadata))
            return Loader::ResultStatus::Error;

        result = LoadMetadata(meta_data);
        if (result != Loader::ResultStatus::Success)
            return result;
        if (cia_header.meta_size >= sizeof(Metadata) + sizeof(Loader::SMDH)) {
            std::vector<u8> smdh_data(sizeof(Loader::SMDH));
            read_result = backend.Read(GetMetadataOffset() + CIA_METADATA_SIZE,
                                       sizeof(Loader::SMDH), smdh_data.data());
            if (read_result.Failed() || *read_result != sizeof(Loader::SMDH))
                return Loader::ResultStatus::Error;

            result = LoadSMDH(smdh_data);
            if (result != Loader::ResultStatus::Success)
                return result;
        }
    }

    return Loader::ResultStatus::Success;
}

Loader::ResultStatus CIAContainer::Load(FileUtil::IOFileBase* file) {
    if (!file->IsOpen())
        return Loader::ResultStatus::Error;

    // Load CIA Header
    std::vector<u8> header_data(sizeof(CIAHeader));
    if (file->ReadBytes(header_data.data(), sizeof(CIAHeader)) != sizeof(CIAHeader))
        return Loader::ResultStatus::Error;

    Loader::ResultStatus result = LoadHeader(header_data);
    if (result != Loader::ResultStatus::Success)
        return result;

    // Load Ticket
    std::vector<u8> ticket_data(cia_header.tik_size);
    file->Seek(GetTicketOffset(), SEEK_SET);
    if (file->ReadBytes(ticket_data.data(), cia_header.tik_size) != cia_header.tik_size)
        return Loader::ResultStatus::Error;

    result = LoadTicket(ticket_data);
    if (result != Loader::ResultStatus::Success)
        return result;

    // Load Title Metadata
    std::vector<u8> tmd_data(cia_header.tmd_size);
    file->Seek(GetTitleMetadataOffset(), SEEK_SET);
    if (file->ReadBytes(tmd_data.data(), cia_header.tmd_size) != cia_header.tmd_size)
        return Loader::ResultStatus::Error;

    result = LoadTitleMetadata(tmd_data);
    if (result != Loader::ResultStatus::Success)
        return result;

    // Load CIA Metadata
    if (cia_header.meta_size) {
        std::vector<u8> meta_data(sizeof(Metadata));
        file->Seek(GetMetadataOffset(), SEEK_SET);
        if (file->ReadBytes(meta_data.data(), sizeof(Metadata)) != sizeof(Metadata))
            return Loader::ResultStatus::Error;

        result = LoadMetadata(meta_data);
        if (result != Loader::ResultStatus::Success)
            return result;
        if (cia_header.meta_size >= sizeof(Metadata) + sizeof(Loader::SMDH)) {
            std::vector<u8> smdh_data(sizeof(Loader::SMDH));
            file->Seek(GetMetadataOffset() + CIA_METADATA_SIZE, SEEK_SET);
            if (file->ReadBytes(smdh_data.data(), sizeof(Loader::SMDH)) != sizeof(Loader::SMDH))
                return Loader::ResultStatus::Error;

            result = LoadSMDH(smdh_data);
            if (result != Loader::ResultStatus::Success)
                return result;
        }
    }

    return Loader::ResultStatus::Success;
}

Loader::ResultStatus CIAContainer::Load(std::unique_ptr<FileUtil::IOFileBase>&& file) {
    cia_io_file = std::move(file);
    return Load(cia_io_file.get());
}

Loader::ResultStatus CIAContainer::Load(std::span<const u8> file_data) {
    Loader::ResultStatus result = LoadHeader(file_data);
    if (result != Loader::ResultStatus::Success)
        return result;

    // Load Ticket
    result = LoadTicket(file_data, GetTicketOffset());
    if (result != Loader::ResultStatus::Success)
        return result;

    // Load Title Metadata
    result = LoadTitleMetadata(file_data, GetTitleMetadataOffset());
    if (result != Loader::ResultStatus::Success)
        return result;

    // Load CIA Metadata
    if (cia_header.meta_size) {
        result = LoadMetadata(file_data, GetMetadataOffset());
        if (result != Loader::ResultStatus::Success)
            return result;
        if (cia_header.meta_size >= sizeof(Metadata) + sizeof(Loader::SMDH)) {
            result = LoadSMDH(file_data, GetMetadataOffset() + CIA_METADATA_SIZE);
            if (result != Loader::ResultStatus::Success)
                return result;
        }
    }

    return Loader::ResultStatus::Success;
}

Loader::ResultStatus CIAContainer::LoadHeader(std::span<const u8> header_data, std::size_t offset) {
    if (header_data.size() - offset < sizeof(CIAHeader)) {
        return Loader::ResultStatus::Error;
    }

    std::memcpy(&cia_header, header_data.data(), sizeof(CIAHeader));
    has_header = true;

    return Loader::ResultStatus::Success;
}

Loader::ResultStatus CIAContainer::LoadTicket(std::span<const u8> ticket_data, std::size_t offset) {
    return cia_ticket.Load(ticket_data, offset);
}

Loader::ResultStatus CIAContainer::LoadTicket(const Ticket& ticket) {
    cia_ticket = ticket;
    return Loader::ResultStatus::Success;
}

Loader::ResultStatus CIAContainer::LoadTitleMetadata(std::span<const u8> tmd_data,
                                                     std::size_t offset) {
    return cia_tmd.Load(tmd_data, offset);
}

Loader::ResultStatus CIAContainer::LoadTitleMetadata(const TitleMetadata& tmd) {
    cia_tmd = tmd;
    return Loader::ResultStatus::Success;
}

Loader::ResultStatus CIAContainer::LoadMetadata(std::span<const u8> meta_data, std::size_t offset) {
    if (meta_data.size() - offset < sizeof(Metadata)) {
        return Loader::ResultStatus::Error;
    }

    std::memcpy(&cia_metadata, meta_data.data(), sizeof(Metadata));

    return Loader::ResultStatus::Success;
}

Loader::ResultStatus CIAContainer::LoadSMDH(std::span<const u8> smdh_data, std::size_t offset) {
    if (smdh_data.size() < sizeof(Loader::SMDH) ||
        offset > smdh_data.size() - sizeof(Loader::SMDH)) {
        return Loader::ResultStatus::Error;
    }

    cia_smdh = std::make_unique<Loader::SMDH>();

    std::memcpy(cia_smdh.get(), smdh_data.data() + offset, sizeof(Loader::SMDH));

    return Loader::ResultStatus::Success;
}

Ticket& CIAContainer::GetTicket() {
    return cia_ticket;
}

const Ticket& CIAContainer::GetTicket() const {
    return cia_ticket;
}

const TitleMetadata& CIAContainer::GetTitleMetadata() const {
    return cia_tmd;
}

std::array<u64, 0x30>& CIAContainer::GetDependencies() {
    return cia_metadata.dependencies;
}

u32 CIAContainer::GetCoreVersion() const {
    return cia_metadata.core_version;
}

const std::unique_ptr<Loader::SMDH>& CIAContainer::GetSMDH() const {
    return cia_smdh;
}

u64 CIAContainer::GetCertificateOffset() const {
    return Common::AlignUp(cia_header.header_size, CIA_SECTION_ALIGNMENT);
}

u64 CIAContainer::GetTicketOffset() const {
    return Common::AlignUp(GetCertificateOffset() + cia_header.cert_size, CIA_SECTION_ALIGNMENT);
}

u64 CIAContainer::GetTitleMetadataOffset() const {
    return Common::AlignUp(GetTicketOffset() + cia_header.tik_size, CIA_SECTION_ALIGNMENT);
}

u64 CIAContainer::GetMetadataOffset() const {
    u64 tmd_end_offset = GetContentOffset();

    // Meta exists after all content in the CIA
    u64 offset = Common::AlignUp(tmd_end_offset + cia_header.content_size, CIA_SECTION_ALIGNMENT);

    return offset;
}

u64 CIAContainer::GetContentOffset(std::size_t index) const {
    u64 offset =
        Common::AlignUp(GetTitleMetadataOffset() + cia_header.tmd_size, CIA_SECTION_ALIGNMENT);
    for (std::size_t i = 0; i < index; i++) {
        offset += GetContentSize(i);
    }
    return offset;
}

u32 CIAContainer::GetCertificateSize() const {
    return cia_header.cert_size;
}

u32 CIAContainer::GetTicketSize() const {
    return cia_header.tik_size;
}

u32 CIAContainer::GetTitleMetadataSize() const {
    return cia_header.tmd_size;
}

u32 CIAContainer::GetMetadataSize() const {
    return cia_header.meta_size;
}

u64 CIAContainer::GetTotalContentSize() const {
    return cia_header.content_size;
}

u64 CIAContainer::GetContentSize(std::size_t index) const {
    // If the content doesn't exist in the CIA, it doesn't have a size.
    if (!IsContentPresent(index)) {
        return 0;
    }

    return cia_tmd.GetContentSizeByIndex(index);
}

bool CIAContainer::IsContentPresent(std::size_t index) const {
    return index < cia_tmd.GetContentCount() &&
           cia_header.IsContentPresent(cia_tmd.GetContentIndexByIndex(index));
}

std::unique_ptr<FileUtil::IOFileBase> CIAContainer::GetContentFile(std::size_t index) const {
    if (!cia_io_file) {
        LOG_ERROR(Service_FS, "missing cia_io_file");
        return std::make_unique<FileUtil::NullIOFile>();
    }
    if (cia_tmd.HasEncryptedContent(&cia_header)) {
        LOG_ERROR(Service_FS, "not supported for encrypted CIA files");
        return std::make_unique<FileUtil::NullIOFile>();
    }
    u64 size = GetContentSize(index);
    u64 offset = GetContentOffset(index);
    if (!size) {
        LOG_ERROR(Service_FS, "index {} not found", index);
        return std::make_unique<FileUtil::NullIOFile>();
    }
    return std::make_unique<FileUtil::SubIOFile>(cia_io_file->OpenCopy(), offset, size);
}

void CIAContainer::Print() const {
    LOG_DEBUG(Service_FS, "Type:               {}", static_cast<u32>(cia_header.type));
    LOG_DEBUG(Service_FS, "Version:            {}\n", static_cast<u32>(cia_header.version));

    LOG_DEBUG(Service_FS, "Certificate Size: 0x{:08x} bytes", GetCertificateSize());
    LOG_DEBUG(Service_FS, "Ticket Size:      0x{:08x} bytes", GetTicketSize());
    LOG_DEBUG(Service_FS, "TMD Size:         0x{:08x} bytes", GetTitleMetadataSize());
    LOG_DEBUG(Service_FS, "Meta Size:        0x{:08x} bytes", GetMetadataSize());
    LOG_DEBUG(Service_FS, "Content Size:     0x{:08x} bytes\n", GetTotalContentSize());

    LOG_DEBUG(Service_FS, "Certificate Offset: 0x{:08x} bytes", GetCertificateOffset());
    LOG_DEBUG(Service_FS, "Ticket Offset:      0x{:08x} bytes", GetTicketOffset());
    LOG_DEBUG(Service_FS, "TMD Offset:         0x{:08x} bytes", GetTitleMetadataOffset());
    LOG_DEBUG(Service_FS, "Meta Offset:        0x{:08x} bytes", GetMetadataOffset());
    for (u16 i = 0; i < cia_tmd.GetContentCount(); i++) {
        LOG_DEBUG(Service_FS, "Content {:x} Offset:   0x{:08x} bytes", i, GetContentOffset(i));
    }
}
const CIAHeader* CIAContainer::GetHeader() {
    return has_header ? &cia_header : nullptr;
}
} // namespace FileSys
