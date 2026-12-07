#pragma once

#include "../data.h"

#include <coffee/graphics/apis/gleam/rhi.h>

namespace blam_render {

/*! The opaque world as seen this frame, kept for the next frame's
 * screen-space reflections (fragments/ssr.glsl); every game's renderer
 * captures it after its opaque pass and binds it to its materials */
struct ssr_capture_t
{
    Matf4                           prev_camera{1.f};
    Vecf4                           params{0.f}; /*!< x on, y 1 for clip-control 0..1 depth */
    std::shared_ptr<gfx::sampler_t> color_sampler, depth_sampler;

    bool active() const
    {
        return params.x > 0.f;
    }

    /* Off unless `enabled`; `camera` is the view the capture is seen from */
    void capture(gfx::api& api, BlamResources const& resources, bool enabled, Matf4 const& camera)
    {
        if(!enabled)
        {
            params.x = 0.f;
            return;
        }
        auto const size = resources.color->size();
        if(!m_color)
        {
            m_color       = api.alloc_texture(gfx::textures::d2, resources.color->m_format, 1);
            m_depth       = api.alloc_texture(gfx::textures::d2, resources.depth->m_format, 1);
            color_sampler = m_color->sampler();
            color_sampler->alloc();
            color_sampler->set_filtering(typing::Filtering::Linear, typing::Filtering::Linear);
            depth_sampler = m_depth->sampler();
            depth_sampler->alloc();
            depth_sampler->set_filtering(typing::Filtering::Nearest, typing::Filtering::Nearest);
        }
        /* Sized by what was asked of it: querying an unallocated texture is an error */
        if(m_size.w != size.w || m_size.h != size.h)
        {
            m_color->alloc({size.w, size.h, 1});
            m_depth->alloc({size.w, size.h, 1});
            m_size = size;
        }
        if(!api.perform_copy(resources.color, m_color) || !api.perform_copy(resources.depth, m_depth))
        {
            params.x = 0.f;
            return;
        }
        f32 zero_to_one = 0.f;
#if GLEAM_MAX_VERSION >= 0x450
        zero_to_one = api.feature_info().program.dsa ? 1.f : 0.f;
#endif
        prev_camera = camera;
        params      = {1.f, zero_to_one, 0.f, 0.f};
    }

  private:
    std::shared_ptr<gfx::texture_2d_t> m_color, m_depth;
    decltype(std::declval<gfx::texture_2d_t>().size()) m_size{};
};

} // namespace blam_render
