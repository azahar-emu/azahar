// Copyright 2024-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include "common/hacks/hack_manager.h"

namespace Common::Hacks {

HackManager hack_manager = {
    .entries = {

        // The following games cannot use the right eye disable hack due to the way they
        // handle rendering.
        {HackType::RIGHT_EYE_DISABLE,
         HackEntry{
             .mode = HackAllowMode::DISALLOW,
             // clang-format off
             .affected_title_ids =
                 {
                     // Luigi's Mansion
                     0x00040000001D1900,
                     0x00040000001D1A00,

                     // Luigi's Mansion 2
                     0x0004000000055F00,
                     0x0004000000076500,
                     0x0004000000076400,
                     0x00040000000D0000,

                     // Rayman Origins
                     0x000400000005A500,
                     0x0004000000084400,
                     0x0004000000057600,

                     // Minecraft: New Nintendo 3DS Edition
                     0x00040000001B8700, // USA
                     0x000400000017CA00, // EUR
                     0x000400000017FD00, // JPN
                 },
             // clang-format on
         }},

        // The following games require accurate multiplication to render properly.
        {HackType::ACCURATE_MULTIPLICATION,
         HackEntry{
             .mode = HackAllowMode::FORCE,
             // clang-format off
             .affected_title_ids =
                 {
                     // The Legend of Zelda: Ocarina of Time 3D
                     0x0004000000033400, // JPN
                     0x0004000000033500, // USA
                     0x0004000000033600, // EUR
                     0x000400000008F800, // KOR
                     0x000400000008F900, // CHI

                     // Mario & Luigi: Superstar Saga + Bowsers Minions
                     0x00040000001B8F00, // USA
                     0x00040000001B9000, // EUR
                     0x0004000000194B00, // JPN

                     // Mario & Luigi: Bowsers Inside Story + Bowser Jrs Journey
                     0x00040000001D1400, // USA
                     0x00040000001D1500, // EUR
                     0x00040000001CA900, // JPN

                     // Mario & Luigi: Paper Jam
                     0x0004000000132600, // JPN
                     0x0004000000132700, // USA
                     0x0004000000132800, // EUR
                     0x000400000018A100, // EUR (Demo)
                 },
             // clang-format on
         }},

        {HackType::DECRYPTION_AUTHORIZED,
         HackEntry{
             .mode = HackAllowMode::ALLOW,
             // clang-format off
             .affected_title_ids =
                 {
                     // NIM
                     0x0004013000002C02, // Normal
                     0x0004013000002C03, // Safe mode
                     0x0004013020002C03, // New 3DS safe mode

                     // DLP
                     0x0004013000002802,
                 },
             // clang-format on
         }},

        {HackType::ONLINE_LLE_REQUIRED,
         HackEntry{
             .mode = HackAllowMode::FORCE,
             // clang-format off
             .affected_title_ids =
                 {
                     // eShop
                     0x0004001000020900, // JPN
                     0x0004001000021900, // USA
                     0x0004001000022900, // EUR
                     0x0004001000027900, // KOR
                     0x0004001000028900, // TWN

                     // System Settings
                     0x0004001000020000, // JPN
                     0x0004001000021000, // USA
                     0x0004001000022000, // EUR
                     0x0004001000026000, // CHN
                     0x0004001000027000, // KOR
                     0x0004001000028000, // TWN

                     // Nintendo Network ID Settings
                     0x000400100002BF00, // JPN
                     0x000400100002C000, // USA
                     0x000400100002C100, // EUR

                     // System Settings
                     0x0004003000008202, // JPN
                     0x0004003000008F02, // USA
                     0x0004003000009802, // EUR
                     0x000400300000A102, // CHN
                     0x000400300000A902, // KOR
                     0x000400300000B102, // TWN

                     // Pretendo Network's Nimbus
                     0x000400000D40D200,
                 },
             // clang-format on
         }},

        {HackType::REGION_FROM_SECURE,
         HackEntry{
             .mode = HackAllowMode::FORCE,
             // clang-format off
             .affected_title_ids =
                 {
                     // eShop
                     0x0004001000020900, // JPN
                     0x0004001000021900, // USA
                     0x0004001000022900, // EUR
                     0x0004001000027900, // KOR
                     0x0004001000028900, // TWN

                     // System Settings
                     0x0004001000020000, // JPN
                     0x0004001000021000, // USA
                     0x0004001000022000, // EUR
                     0x0004001000026000, // CHN
                     0x0004001000027000, // KOR
                     0x0004001000028000, // TWN

                     // Nintendo Network ID Settings
                     0x000400100002BF00, // JPN
                     0x000400100002C000, // USA
                     0x000400100002C100, // EUR

                     // System Settings
                     0x0004003000008202, // JPN
                     0x0004003000008F02, // USA
                     0x0004003000009802, // EUR
                     0x000400300000A102, // CHN
                     0x000400300000A902, // KOR
                     0x000400300000B102, // TWN

                     // NIM
                     0x0004013000002C02, // Normal
                     0x0004013000002C03, // Safe mode
                     0x0004013020002C03, // New 3DS safe mode

                     // ACT
                     0x0004013000003802, // Normal

                     // FRD
                     0x0004013000003202, // Normal
                     0x0004013000003203, // Safe mode
                     0x0004013020003203, // New 3DS safe mode
                 },
             // clang-format on
         }},
        {HackType::REQUIRES_SHADER_FIXUP,
         HackEntry{
             .mode = HackAllowMode::FORCE,
             // clang-format off
             .affected_title_ids = {},
             // clang-format on
         }},
        {HackType::SPOOF_FRIEND_CODE_SEED,
         HackEntry{
             .mode = HackAllowMode::FORCE,
             // clang-format off
             .affected_title_ids =
                 {
                     // Luigi's Mansion 3ds
                     0x00040000001D1800, // JPN
                     0x00040000001D1900, // USA
                     0x00040000001D1A00, // EUR
                 },
             // clang-format on
         }},
        {HackType::DELAY_TEXTURE_COPY_COMPLETION,
         HackEntry{
             .mode = HackAllowMode::FORCE,
             // clang-format off
             .affected_title_ids =
                 {
                     // Super Mario 3D Land
                     0x0004000000054100, // JPN
                     0x0004000000054000, // USA
                     0x0004000000053F00, // EUR
                     0x0004000000089E00, // CHN
                     0x0004000000089D00, // KOR
                 },
             // clang-format on
         }},
        // The following applications reinterpret color buffers between 16 bit formats,
        // they need accurate color truncation so that the delicate bit magic works as intended.
        {HackType::ACCURATE_COLOR_TRUNCATION,
         HackEntry{
             .mode = HackAllowMode::FORCE,
             // clang-format off
             .affected_title_ids =
                 {
                     // 3D Space Harrier
                     0x00040000000C9300, // JPN
                     0x00040000000C0C00, // USA
                     0x00040000000C0700, // EUR

                     // 3D Super Hang-On
                     0x00040000000D7B00, // JPN
                     0x00040000000C0D00, // USA
                     0x00040000000C0A00, // EUR

                     // 3D Out Run
                     0x0004000000128900, // JPN
                     0x0004000000158A00, // USA
                     0x0004000000157F00, // EUR

                     // 3D After Burner II
                     0x0004000000114200, // JPN
                     0x0004000000158900, // USA
                     0x0004000000157A00, // EUR

                     // 3D Thunder Blade
                     0x0004000000128A00, // JPN
                     0x0004000000158C00, // USA
                     0x0004000000158200, // EUR

                     // 3D Galaxy Force II
                     0x00040000000FB900, // JPN
                     0x00040000000C0B00, // USA
                     0x00040000000C0900, // EUR

                     // 3D Power Drift
                     0x00040000001A6100, // JPN

                     // SEGA 3D Classics Collection
                     0x0004000000180E00, // JPN
                     0x0004000000185E00, // USA
                     0x000400000019A700, // EUR

                     // SEGA 3D Fukkoku Archives
                     0x0004000000154000, // JPN

                     // SEGA 3D Fukkoku Archives 3 Final Stage
                     0x00040000001AA300, // JPN
                 },
             // clang-format on
         }},
        {HackType::PRESERVE_FILE_READ_QUEUE_TAIL,
         HackEntry{
             .mode = HackAllowMode::FORCE,
             .affected_title_ids =
                 {
                     0x0004000000035800, // Ridge Racer 3D (USA)
                     0x0004000000033B00, // Ridge Racer 3D (EUR)
                     0x0004000000032800, // Ridge Racer 3D (JPN)
                 },
         }},
    }};
}
