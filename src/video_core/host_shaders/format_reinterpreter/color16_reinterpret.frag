// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

//? #version 430 core

// Reinterprets the bits of a RGB565, RGB5A1 or RGBA4 surface as another of these formats.
// Each pair of formats is a variant built with SRC_FORMAT and DST_FORMAT defined.

#define RGB565 0
#define RGB5A1 1
#define RGBA4 2

precision highp int;
precision highp float;

layout(location = 0) in mediump vec2 tex_coord;
layout(location = 0) out vec4 frag_color;

layout(binding = 0) uniform highp sampler2D source;

void main() {
    ivec2 coord = ivec2(tex_coord * vec2(textureSize(source, 0)));
    uvec4 color = uvec4(round(texelFetch(source, coord, 0) * 255.0));

#if SRC_FORMAT == RGB565
    uvec3 src = (color.rgb >> uvec3(3u, 2u, 3u)) << uvec3(11u, 5u, 0u);
    uint raw = src.r | src.g | src.b;
#elif SRC_FORMAT == RGB5A1
    uvec4 src = (color >> uvec4(3u, 3u, 3u, 7u)) << uvec4(11u, 6u, 1u, 0u);
    uint raw = src.r | src.g | src.b | src.a;
#elif SRC_FORMAT == RGBA4
    uvec4 src = (color >> 4u) << uvec4(12u, 8u, 4u, 0u);
    uint raw = src.r | src.g | src.b | src.a;
#endif

    // Repeat the bits as the PICA does, so that RGBA8 backed surfaces get the same values
#if DST_FORMAT == RGB565
    uvec3 dst = (uvec3(raw) >> uvec3(11u, 5u, 0u)) & uvec3(0x1Fu, 0x3Fu, 0x1Fu);
    uvec4 result = uvec4((dst << uvec3(3u, 2u, 3u)) | (dst >> uvec3(2u, 4u, 2u)), 255u);
#elif DST_FORMAT == RGB5A1
    uvec4 dst = (uvec4(raw) >> uvec4(11u, 6u, 1u, 0u)) & uvec4(0x1Fu, 0x1Fu, 0x1Fu, 0x1u);
    uvec4 result = uvec4((dst.rgb << 3u) | (dst.rgb >> 2u), dst.a * 255u);
#elif DST_FORMAT == RGBA4
    uvec4 result = ((uvec4(raw) >> uvec4(12u, 8u, 4u, 0u)) & 0xFu) * 17u;
#endif

    frag_color = vec4(result) / 255.0;
}
