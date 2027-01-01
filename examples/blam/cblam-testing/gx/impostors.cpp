#include "gx/impostors.h"

#include <glm/gtc/matrix_transform.hpp>
#include <new>

namespace gx {
namespace {

constexpr f32 away      = 20.f; /*!< In sizes of the model: nearly without perspective */

/* Two levels of 16-bit texels */
u32 bytes_of(u32 width, u32 height)
{
    return width * height * 2 + width * height / 2;
}

/* The corner of the framebuffer that pictures are drawn in, emptied. Only
 * copying does that, so a small copy goes nowhere */
void empty_corner(u16 width, u16 height, GXColor const& color)
{
    alignas(32) static u8 nowhere[128 / 2 * 256 / 2 / 2];
    GX_SetZMode(GX_TRUE, GX_ALWAYS, GX_TRUE);
    GX_SetColorUpdate(GX_TRUE);
    GX_SetAlphaUpdate(GX_TRUE);
    GX_SetCopyClear(color, 0x00ffffff);
    GX_SetTexCopySrc(0, 0, width, height);
    GX_SetTexCopyDst(width / 2, height / 2, GX_TF_I4, GX_TRUE);
    GX_CopyTex(nowhere, GX_TRUE);
    GX_PixModeSync();
    GX_SetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
}

} // namespace

std::optional<impostors_t::shot_t> impostors_t::begin(
    entry_t& entry, Model const& model, Vecf3 const& facing, std::pmr::memory_resource& memory)
{
    u16 const width = entry.width(), height = entry.height();
    if(!entry.texture)
    {
        u32 const bytes = bytes_of(width, height);
        void*     texels;
        try
        {
            texels = memory.allocate(bytes, 32);
        } catch(std::bad_alloc const&)
        {
            return std::nullopt;
        }
        DCInvalidateRange(texels, bytes);
        entry.texture = texture_ptr(
            new gexxo::texture_t(gexxo::textures::type::d2, typing::pixels::PixDesc{}, 1),
            [texels, bytes, &memory](gexxo::texture_t* texture) {
                delete texture;
                memory.deallocate(texels, bytes, 32);
            });
        entry.texture->init_raw(texels, width, height, GX_TF_RGB5A3, GX_CLAMP, GX_CLAMP, 1);
    }

    /* The framebuffer has no alpha but in this format */
    GX_SetPixelFmt(GX_PF_RGBA6_Z24, GX_ZC_LINEAR);
    empty_corner(width, height, GXColor{0, 0, 0, 0});
    GX_SetDstAlpha(GX_TRUE, 255);
    GX_SetViewport(0, 0, width, height, 0.f, 1.f);
    GX_SetScissor(0, 0, width, height);

    f32 const   scale = glm::length(Vecf3(model.transform[2]));
    f32 const   half  = (entry.top - entry.bottom) * .5f * scale * margin;
    f32 const   reach = entry.reach * scale * margin;
    f32 const   size  = std::max(half, reach);
    f32 const   from  = size * away;
    Vecf3 const middle =
        Vecf3(model.transform[3]) + Vecf3(0.f, 0.f, (entry.top + entry.bottom) * .5f * scale);
    return shot_t{
        .view = glm::lookAt(middle - facing * from, middle, Vecf3(0.f, 0.f, 1.f)),
        .lens = {
            .fov_y  = glm::degrees(2.f * std::atan(half / from)),
            .aspect = reach / half,
            .z_near = from - size * 2.f,
            .z_far  = from + size * 2.f,
        }};
}

void impostors_t::end(entry_t& entry, Vecf3 const& facing, GXColor const& clear)
{
    u16 const width = entry.width(), height = entry.height();
    u8*       out   = static_cast<u8*>(MEM_PHYSICAL_TO_K0(GX_GetTexObjData(&entry.texture->m_obj)));
    GX_SetDstAlpha(GX_FALSE, 0);
    GX_SetTexCopySrc(0, 0, width, height);
    for(u32 level = 0; level < 2; level++)
    {
        GX_SetTexCopyDst(width >> level, height >> level, GX_TF_RGB5A3, level ? GX_TRUE : GX_FALSE);
        GX_CopyTex(out, GX_FALSE);
        out += width * height * 2;
    }
    GX_PixModeSync();
    GX_InvalidateTexAll();

    GX_SetPixelFmt(GX_PF_RGB8_Z24, GX_ZC_LINEAR);
    empty_corner(width, height, clear);
    auto const fb = gexxo::framebufferSize();
    GX_SetScissor(0, 0, fb.w, fb.h);
    gexxo::detail::depth_range(0.f, 1.f);
    entry.facing = facing;
}

} // namespace gx
