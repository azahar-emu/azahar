// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <optional>
#include <fmt/format.h>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "video_core/rasterizer_cache/pixel_format.h"
#include "video_core/renderer_opengl/gl_blit_helper.h"
#include "video_core/renderer_opengl/gl_driver.h"
#include "video_core/renderer_opengl/gl_state.h"
#include "video_core/renderer_opengl/gl_texture_runtime.h"

#include "video_core/host_shaders/format_reinterpreter/color16_reinterpret_frag.h"
#include "video_core/host_shaders/format_reinterpreter/d24s8_to_rgba8_frag.h"
#include "video_core/host_shaders/format_reinterpreter/d24s8_to_rgba8_ms_frag.h"
#include "video_core/host_shaders/full_screen_triangle_vert.h"
#include "video_core/host_shaders/texture_filtering/bicubic_frag.h"
#include "video_core/host_shaders/texture_filtering/mmpx_frag.h"
#include "video_core/host_shaders/texture_filtering/pass_through_frag.h"
#include "video_core/host_shaders/texture_filtering/refine_frag.h"
#include "video_core/host_shaders/texture_filtering/scale_force_frag.h"
#include "video_core/host_shaders/texture_filtering/x_gradient_frag.h"
#include "video_core/host_shaders/texture_filtering/xbrz_freescale_frag.h"
#include "video_core/host_shaders/texture_filtering/y_gradient_frag.h"

namespace OpenGL {

using Settings::TextureFilter;
using VideoCore::SurfaceType;

namespace {

struct TempTexture {
    OGLTexture tex;
    OGLFramebuffer fbo;
};

OGLSampler CreateSampler(GLenum filter) {
    OGLSampler sampler;
    sampler.Create();
    glSamplerParameteri(sampler.handle, GL_TEXTURE_MIN_FILTER, filter);
    glSamplerParameteri(sampler.handle, GL_TEXTURE_MAG_FILTER, filter);
    glSamplerParameteri(sampler.handle, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glSamplerParameteri(sampler.handle, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return sampler;
}

OGLProgram CreateProgram(std::string_view frag, std::string_view debug_name) {
    OGLProgram program;
    program.SetDebugName(debug_name);
    program.Create(HostShaders::FULL_SCREEN_TRIANGLE_VERT, frag);
    glProgramUniform2f(program.handle, 0, 1.f, 1.f);
    glProgramUniform2f(program.handle, 1, 0.f, 0.f);
    return program;
}

constexpr std::array COLOR16_FORMATS = {
    VideoCore::PixelFormat::RGB565, VideoCore::PixelFormat::RGB5A1, VideoCore::PixelFormat::RGBA4};

std::optional<std::size_t> Color16Index(VideoCore::PixelFormat format) {
    const auto it = std::find(COLOR16_FORMATS.begin(), COLOR16_FORMATS.end(), format);
    if (it == COLOR16_FORMATS.end()) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(it - COLOR16_FORMATS.begin());
}

} // Anonymous namespace

BlitHelper::BlitHelper(const Driver& driver_)
    : driver{driver_}, linear_sampler{CreateSampler(GL_LINEAR)},
      nearest_sampler{CreateSampler(GL_NEAREST)},
      bicubic_program{CreateProgram(HostShaders::BICUBIC_FRAG, "BICUBIC_FRAG")},
      pass_through_program{CreateProgram(HostShaders::PASS_THROUGH_FRAG, "PASS_THROUGH_FRAG")},
      scale_force_program{CreateProgram(HostShaders::SCALE_FORCE_FRAG, "SCALE_FORCE_FRAG")},
      xbrz_program{CreateProgram(HostShaders::XBRZ_FREESCALE_FRAG, "XBRZ_FREESCALE_FRAG")},
      mmpx_program{CreateProgram(HostShaders::MMPX_FRAG, "MMPX_FRAG")},
      gradient_x_program{CreateProgram(HostShaders::X_GRADIENT_FRAG, "X_GRADIENT_FRAG")},
      gradient_y_program{CreateProgram(HostShaders::Y_GRADIENT_FRAG, "Y_GRADIENT_FRAG")},
      refine_program{CreateProgram(HostShaders::REFINE_FRAG, "REFINE_FRAG")},
      d24s8_to_rgba8{CreateProgram(HostShaders::D24S8_TO_RGBA8_FRAG, "D24S8_TO_RGBA8_FRAG")},
      d24s8_to_rgba8_ms{
          CreateProgram(HostShaders::D24S8_TO_RGBA8_MS_FRAG, "D24S8_TO_RGBA8_MS_FRAG")} {
    for (std::size_t src = 0; src < COLOR16_FORMATS.size(); src++) {
        for (std::size_t dst = 0; dst < COLOR16_FORMATS.size(); dst++) {
            if (src == dst) {
                continue;
            }
            const auto src_name = VideoCore::PixelFormatAsString(COLOR16_FORMATS[src]);
            const auto dst_name = VideoCore::PixelFormatAsString(COLOR16_FORMATS[dst]);
            const std::string source =
                fmt::format("#define SRC_FORMAT {}\n#define DST_FORMAT {}\n{}", src_name, dst_name,
                            HostShaders::COLOR16_REINTERPRET_FRAG);
            color16_reinterpret[src][dst] = CreateProgram(
                source, fmt::format("COLOR16_REINTERPRET_FRAG_{}_TO_{}", src_name, dst_name));
        }
    }
    vao.Create();
    read_fbo.Create();
    draw_fbo.Create();
    state.draw.vertex_array = vao.handle;
    for (u32 i = 0; i < 3; i++) {
        state.texture_units[i].sampler = i == 2 ? nearest_sampler.handle : linear_sampler.handle;
    }
    if (driver.IsOpenGLES()) {
        LOG_INFO(Render_OpenGL,
                 "Texture views are unsupported, reinterpretation will do intermediate copy");
        temp_tex.Create();
        use_texture_view = false;
    }
}

BlitHelper::~BlitHelper() = default;

bool BlitHelper::ConvertDS24S8ToRGBA8(Surface& source, Surface& dest,
                                      const VideoCore::TextureCopy& copy) {
    OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    const bool multisample = (source.sample_count > 1) && (dest.sample_count > 1);
    const GLuint textarget = multisample ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D;

    state.texture_units[0].texture_2d = source.Handle(multisample ? 3 : 1);
    state.texture_units[0].target = textarget;
    state.texture_units[0].sampler = 0;
    state.texture_units[1].sampler = 0;

    if (use_texture_view) {
        temp_tex.Create();
        glActiveTexture(GL_TEXTURE1);
        glTextureView(temp_tex.handle, textarget, source.Handle(multisample ? 3 : 1),
                      GL_DEPTH24_STENCIL8, 0, 1, 0, 1);
        if (!multisample) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        }
    } else if (copy.extent.width > temp_extent.width || copy.extent.height > temp_extent.height) {
        temp_extent = copy.extent;
        temp_tex.Release();
        temp_tex.Create();
        state.texture_units[1].texture_2d = temp_tex.handle;
        state.texture_units[1].target = textarget;
        state.Apply();
        glActiveTexture(GL_TEXTURE1);

        if (multisample) {
            glTexStorage2DMultisample(textarget, source.sample_count, GL_DEPTH24_STENCIL8,
                                      temp_extent.width, temp_extent.height, true);

        } else {
            glTexStorage2D(textarget, 1, GL_DEPTH24_STENCIL8, temp_extent.width,
                           temp_extent.height);
            glTexParameteri(textarget, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(textarget, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        }
    }
    state.texture_units[1].texture_2d = temp_tex.handle;
    state.texture_units[1].target = textarget;
    state.Apply();

    glActiveTexture(GL_TEXTURE1);
    if (!use_texture_view) {
        glCopyImageSubData(source.Handle(multisample ? 3 : 1), textarget, 0, copy.src_offset.x,
                           copy.src_offset.y, 0, temp_tex.handle, textarget, 0, copy.src_offset.x,
                           copy.src_offset.y, 0, copy.extent.width, copy.extent.height, 1);
    }
    glTexParameteri(textarget, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);

    const Common::Rectangle src_rect{copy.src_offset.x, copy.src_offset.y + copy.extent.height,
                                     copy.src_offset.x + copy.extent.width, copy.src_offset.x};
    const Common::Rectangle dst_rect{copy.dst_offset.x, copy.dst_offset.y + copy.extent.height,
                                     copy.dst_offset.x + copy.extent.width, copy.dst_offset.x};

    OGLProgram& blit_program = multisample ? d24s8_to_rgba8_ms : d24s8_to_rgba8;
    SetParams(blit_program, source.RealExtent(), src_rect);
    Draw(blit_program, dest.Handle(multisample ? 3 : 1), draw_fbo.handle, 0, dst_rect, multisample);

    if (use_texture_view) {
        temp_tex.Release();
    }

    // Restore the sampler handles
    state.texture_units[0].sampler = linear_sampler.handle;
    state.texture_units[1].sampler = linear_sampler.handle;

    if (multisample) {
        // Resolve the destination image if needed
        ResolveTexture(dest, copy.dst_level, copy.dst_layer);
    }

    return true;
}

bool BlitHelper::ReinterpretColor16(Surface& source, Surface& dest,
                                    const VideoCore::TextureCopy& copy) {
    const auto src_index = Color16Index(source.pixel_format);
    const auto dst_index = Color16Index(dest.pixel_format);
    if (!src_index || !dst_index || copy.src_level != 0 || copy.dst_level != 0) {
        return false;
    }
    OGLProgram& program = color16_reinterpret[*src_index][*dst_index];

    OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    const bool multisample = (source.sample_count > 1) && (dest.sample_count > 1);

    state.texture_units[0].texture_2d = source.Handle(multisample ? 3 : 1);

    const Common::Rectangle src_rect{copy.src_offset.x, copy.src_offset.y + copy.extent.height,
                                     copy.src_offset.x + copy.extent.width, copy.src_offset.y};
    const Common::Rectangle dst_rect{copy.dst_offset.x, copy.dst_offset.y + copy.extent.height,
                                     copy.dst_offset.x + copy.extent.width, copy.dst_offset.y};

    SetParams(program, source.RealExtent(), src_rect);
    Draw(program, dest.Handle(multisample ? 3 : 1), draw_fbo.handle, 0, dst_rect, multisample);

    if (multisample) {
        // Resolve the destination image if needed
        ResolveTexture(dest, copy.dst_level, copy.dst_layer);
    }

    return true;
}

void BlitHelper::ResolveTexture(Surface& surface, u32 level, u32 layer) {
    OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    state.draw.read_framebuffer = read_fbo.handle;
    state.draw.draw_framebuffer = draw_fbo.handle;
    state.texture_units[0].texture_2d = 0;
    state.texture_units[1].texture_2d = 0;
    state.texture_units[2].texture_2d = 0;
    state.Apply();

    surface.Attach(GL_READ_FRAMEBUFFER, level, layer, 3);
    surface.Attach(GL_DRAW_FRAMEBUFFER, level, layer, 1);
    const GLbitfield buffer_mask = surface.type == SurfaceType::Depth ? GL_DEPTH_BUFFER_BIT
                                   : surface.type == SurfaceType::DepthStencil
                                       ? (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)
                                       : GL_COLOR_BUFFER_BIT;
    glBlitFramebuffer(0, 0, surface.GetScaledWidth(), surface.GetScaledHeight(), 0, 0,
                      surface.GetScaledWidth(), surface.GetScaledHeight(), buffer_mask, GL_NEAREST);
}

void BlitHelper::BlitMultisample(Surface& surface, const VideoCore::TextureBlit& blit) {
    if (surface.sample_count == 1) {
        LOG_ERROR(Render_OpenGL, "Unable to do a multisample blit to a non-multisample surface");
        return;
    }

    const bool is_depth_stencil =
        surface.type == SurfaceType::Depth || surface.type == SurfaceType::DepthStencil;
    if (is_depth_stencil) {
        LOG_ERROR(Render_OpenGL, "Unable to emulate a requested non-multisample depth/stencil blit "
                                 "to a multisample surface");
        return;
        // TODO(wunk): Use GL_ARB_shader_stencil_export to emulate this blit, similar to Vulkan.
    }

    // Render into the MSAA texture from the base/scaled texture using a simple pass-through shader
    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });
    state.texture_units[0].texture_2d = surface.Handle();
    state.texture_units[0].target = GL_TEXTURE_2D;
    state.texture_units[0].sampler = nearest_sampler.handle;
    // Disable sample shading for the blit, as we want one sample from the source
    // texture to be used for all samples in the destination texture
    state.multisample.sample_shading = GL_FALSE;
    SetParams(pass_through_program, surface.RealExtent(false), blit.src_rect);
    Draw(pass_through_program, surface.Handle(3), draw_fbo.handle, blit.dst_level, blit.dst_rect,
         true);
}

bool BlitHelper::Filter(Surface& surface, const VideoCore::TextureBlit& blit) {
    const auto filter = Settings::values.texture_filter.GetValue();
    const bool is_depth =
        surface.type == SurfaceType::Depth || surface.type == SurfaceType::DepthStencil;
    if (filter == Settings::TextureFilter::NoFilter || is_depth) {
        return false;
    }
    if (blit.src_level != 0) {
        return true;
    }

    switch (filter) {
    case TextureFilter::Anime4K:
        FilterAnime4K(surface, blit);
        break;
    case TextureFilter::Bicubic:
        FilterBicubic(surface, blit);
        break;
    case TextureFilter::ScaleForce:
        FilterScaleForce(surface, blit);
        break;
    case TextureFilter::xBRZ:
        FilterXbrz(surface, blit);
        break;
    case TextureFilter::MMPX:
        FilterMMPX(surface, blit);
        break;
    default:
        LOG_ERROR(Render_OpenGL, "Unknown texture filter {}", filter);
    }

    return true;
}

void BlitHelper::FilterAnime4K(Surface& surface, const VideoCore::TextureBlit& blit) {
    static constexpr u8 internal_scale_factor = 2;

    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    const auto& tuple = surface.Tuple();
    const u32 src_width = blit.src_rect.GetWidth();
    const u32 src_height = blit.src_rect.GetHeight();
    const Common::Rectangle<u32> temp_rect{0, src_height * internal_scale_factor,
                                           src_width * internal_scale_factor, 0};

    const auto setup_temp_tex = [&](GLint internal_format, GLint format, u32 width, u32 height) {
        TempTexture texture;
        texture.fbo.Create();
        texture.tex.Create();
        state.texture_units[1].texture_2d = texture.tex.handle;
        state.texture_units[1].target = GL_TEXTURE_2D;
        state.draw.draw_framebuffer = texture.fbo.handle;
        state.Apply();
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, texture.tex.handle);
        glTexStorage2D(GL_TEXTURE_2D, 1, internal_format, width, height);
        return texture;
    };

    // Create intermediate textures
    auto SRC = setup_temp_tex(tuple.internal_format, tuple.format, src_width, src_height);
    auto XY = setup_temp_tex(GL_RG16F, GL_RG, temp_rect.GetWidth(), temp_rect.GetHeight());
    auto LUMAD = setup_temp_tex(GL_R16F, GL_RED, temp_rect.GetWidth(), temp_rect.GetHeight());

    // Copy to SRC
    glCopyImageSubData(surface.Handle(0), GL_TEXTURE_2D, 0, blit.src_rect.left,
                       blit.src_rect.bottom, 0, SRC.tex.handle, GL_TEXTURE_2D, 0, 0, 0, 0,
                       src_width, src_height, 1);

    state.texture_units[0].texture_2d = SRC.tex.handle;
    state.texture_units[1].texture_2d = LUMAD.tex.handle;
    state.texture_units[2].texture_2d = XY.tex.handle;

    state.texture_units[0].target = GL_TEXTURE_2D;
    state.texture_units[1].target = GL_TEXTURE_2D;
    state.texture_units[2].target = GL_TEXTURE_2D;

    // gradient x pass
    Draw(gradient_x_program, XY.tex.handle, XY.fbo.handle, 0, temp_rect);

    // gradient y pass
    Draw(gradient_y_program, LUMAD.tex.handle, LUMAD.fbo.handle, 0, temp_rect);

    // refine pass
    Draw(refine_program, surface.Handle(), draw_fbo.handle, blit.dst_level, blit.dst_rect);

    // These will have handles from the previous texture that was filtered, reset them to avoid
    // binding invalid textures.
    state.texture_units[0].texture_2d = 0;
    state.texture_units[1].texture_2d = 0;
    state.texture_units[2].texture_2d = 0;
    state.Apply();
}

void BlitHelper::FilterBicubic(Surface& surface, const VideoCore::TextureBlit& blit) {
    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });
    state.texture_units[0].texture_2d = surface.Handle(0);
    state.texture_units[0].target = GL_TEXTURE_2D;
    SetParams(bicubic_program, surface.RealExtent(false), blit.src_rect);
    Draw(bicubic_program, surface.Handle(), draw_fbo.handle, blit.dst_level, blit.dst_rect);
}

void BlitHelper::FilterScaleForce(Surface& surface, const VideoCore::TextureBlit& blit) {
    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });
    state.texture_units[0].texture_2d = surface.Handle(0);
    state.texture_units[0].target = GL_TEXTURE_2D;
    SetParams(scale_force_program, surface.RealExtent(false), blit.src_rect);
    Draw(scale_force_program, surface.Handle(), draw_fbo.handle, blit.dst_level, blit.dst_rect);
}

void BlitHelper::FilterXbrz(Surface& surface, const VideoCore::TextureBlit& blit) {
    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });
    state.texture_units[0].texture_2d = surface.Handle(0);
    state.texture_units[0].target = GL_TEXTURE_2D;
    glProgramUniform1f(xbrz_program.handle, 2, static_cast<GLfloat>(surface.res_scale));
    SetParams(xbrz_program, surface.RealExtent(false), blit.src_rect);
    Draw(xbrz_program, surface.Handle(), draw_fbo.handle, blit.dst_level, blit.dst_rect);
}

void BlitHelper::FilterMMPX(Surface& surface, const VideoCore::TextureBlit& blit) {
    static constexpr u8 internal_scale_factor = 2;
    const OpenGLState prev_state = OpenGLState::GetCurState();
    SCOPE_EXIT({ prev_state.Apply(); });

    const auto temp_rect{blit.src_rect * internal_scale_factor};
    const u32 tw = temp_rect.GetWidth();
    const u32 th = temp_rect.GetHeight();
    
    const auto& tuple = surface.Tuple();
    TempTexture INTERMEDIATE;
    INTERMEDIATE.fbo.Create();
    INTERMEDIATE.tex.Create();
    
    glBindTexture(GL_TEXTURE_2D, INTERMEDIATE.tex.handle);
    glTexStorage2D(GL_TEXTURE_2D, 1, tuple.internal_format, tw, th);

    state.texture_units[0].texture_2d = surface.Handle(0);
    state.texture_units[0].sampler = nearest_sampler.handle; 
    state.texture_units[0].target = GL_TEXTURE_2D;
  
    state.draw.draw_framebuffer = INTERMEDIATE.fbo.handle;
    
    state.Apply();

    // MMPX
    SetParams(mmpx_program, surface.RealExtent(false), blit.src_rect);
    Draw(mmpx_program, INTERMEDIATE.tex.handle, INTERMEDIATE.fbo.handle, 0, temp_rect);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, INTERMEDIATE.fbo.handle);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo.handle);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, surface.Handle(), blit.dst_level);

    // Upscale 2x (GL_LINEAR/GL_NEAREST)
    glBlitFramebuffer(0, 0, tw, th,
                      blit.dst_rect.left, blit.dst_rect.bottom, blit.dst_rect.right, blit.dst_rect.top,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);

}

void BlitHelper::SetParams(OGLProgram& program, const VideoCore::Extent& src_extent,
                           Common::Rectangle<u32> src_rect) {
    glProgramUniform2f(
        program.handle, 0,
        static_cast<float>(src_rect.right - src_rect.left) / static_cast<float>(src_extent.width),
        static_cast<float>(src_rect.top - src_rect.bottom) / static_cast<float>(src_extent.height));
    glProgramUniform2f(program.handle, 1,
                       static_cast<float>(src_rect.left) / static_cast<float>(src_extent.width),
                       static_cast<float>(src_rect.bottom) / static_cast<float>(src_extent.height));
}

void BlitHelper::Draw(OGLProgram& program, GLuint dst_tex, GLuint dst_fbo, u32 dst_level,
                      Common::Rectangle<u32> dst_rect, bool multisample) {
    state.draw.draw_framebuffer = dst_fbo;
    state.draw.shader_program = program.handle;
    state.viewport.x = dst_rect.left;
    state.viewport.y = dst_rect.bottom;
    state.viewport.width = dst_rect.GetWidth();
    state.viewport.height = dst_rect.GetHeight();
    state.Apply();

    const GLuint textarget = multisample ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D;

    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, textarget, dst_tex,
                           dst_level);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, textarget, 0, 0);

    glDrawArrays(GL_TRIANGLES, 0, 3);
}

} // namespace OpenGL
