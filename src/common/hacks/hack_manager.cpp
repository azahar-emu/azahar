// Copyright 2024-2025 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <array>
#include <cstring>
#include <cryptopp/sha.h>
#include "common/logging/log.h"
#include "common/swap.h"
#include "hack_manager.h"

namespace Common::Hacks {
const HackEntry* HackManager::GetHack(const HackType& type, u64 title_id) {
    auto range = entries.equal_range(type);

    for (auto it = range.first; it != range.second; it++) {
        auto tid_found = std::find(it->second.affected_title_ids.begin(),
                                   it->second.affected_title_ids.end(), title_id);
        if (tid_found != it->second.affected_title_ids.end()) {
            return &it->second;
        }
    }

    return nullptr;
}

void HackManager::ApplyCodePatches(u64 title_id, VAddr text_address, std::span<u8> text) {
    if (!OverrideBooleanSetting(HackType::PRESERVE_FILE_READ_QUEUE_TAIL, title_id, false) ||
        text_address != 0x00100000) {
        return;
    }

    struct CodePatch {
        u64 title_id;
        u32 text_size;
        u32 instruction_offset;
        std::array<u8, CryptoPP::SHA256::DIGESTSIZE> text_hash;
    };
    static constexpr std::array patches{
        CodePatch{
            // USA
            .title_id = 0x0004000000035800,
            .text_size = 0x27B000,
            .instruction_offset = 0x22D384,
            .text_hash =
                {
                    0x6E, 0xFA, 0x4D, 0x94, 0x4D, 0x63, 0xAD, 0x0A, 0xB6, 0x5D, 0x5D,
                    0xC9, 0x97, 0xEE, 0x64, 0x81, 0xE1, 0x55, 0x00, 0x5E, 0x2E, 0xE4,
                    0xE0, 0x1C, 0x7C, 0x5C, 0x97, 0xE5, 0xAE, 0xAC, 0xAD, 0x23,
                },
        },
        CodePatch{
            // EUR
            .title_id = 0x0004000000033B00,
            .text_size = 0x27B000,
            .instruction_offset = 0x22D3C4,
            .text_hash =
                {
                    0x39, 0x07, 0x57, 0xE4, 0x38, 0x72, 0xD5, 0xA6, 0xAB, 0xEC, 0xA9,
                    0x17, 0xF2, 0xC8, 0xA1, 0x42, 0x94, 0xFB, 0xE0, 0x63, 0xB1, 0xFF,
                    0x00, 0xAD, 0x74, 0x6F, 0x76, 0xC0, 0x24, 0x44, 0x3B, 0x52,
                },
        },
        CodePatch{
            // JPN
            .title_id = 0x0004000000032800,
            .text_size = 0x27B000,
            .instruction_offset = 0x22D36C,
            .text_hash =
                {
                    0x26, 0x66, 0x7C, 0xC5, 0xBB, 0xC7, 0x23, 0x70, 0x63, 0x88, 0xB3,
                    0x7F, 0xF9, 0x62, 0x53, 0x8D, 0xF4, 0x6F, 0xF5, 0xF7, 0x67, 0xCF,
                    0x0E, 0x74, 0x43, 0x53, 0x23, 0x9D, 0x3D, 0xE3, 0x80, 0x2A,
                },
        },
        CodePatch{
            // JPN (Rev 2)
            .title_id = 0x0004000000032800,
            .text_size = 0x27C000,
            .instruction_offset = 0x22D824,
            .text_hash =
                {
                    0x26, 0xB7, 0xCD, 0x84, 0x3D, 0x32, 0x76, 0x64, 0xA6, 0xDC, 0x75,
                    0xAB, 0x30, 0x33, 0x3E, 0xE8, 0x47, 0xE1, 0x24, 0x8D, 0x09, 0x89,
                    0x67, 0x4E, 0x8E, 0x2D, 0x80, 0x22, 0xED, 0x30, 0x3D, 0xE7,
                },
        },
    };

    for (const auto& patch : patches) {
        if (title_id != patch.title_id || text.size() != patch.text_size) {
            continue;
        }
        std::array<u8, CryptoPP::SHA256::DIGESTSIZE> hash;
        CryptoPP::SHA256{}.CalculateDigest(hash.data(), text.data(), text.size());
        if (hash != patch.text_hash) {
            continue;
        }

        // Keep the tail pointing to the last pending read.
        const u32_le skip_tail_update{0xEA000009};
        std::memcpy(text.data() + patch.instruction_offset, &skip_tail_update,
                    sizeof(skip_tail_update));
        LOG_INFO(Loader, "Patched file-read queue instruction for {:016X}", title_id);
        return;
    }
}
} // namespace Common::Hacks
