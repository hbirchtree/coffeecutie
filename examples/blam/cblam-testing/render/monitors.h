#pragma once

#include "components.h"
#include "render/rendering.h"

/* What shiny meshes reflect where the screen has nothing: the map's fog and
 * sun */
struct surroundings_t
{
    Vecf3 horizon{0.f};
    Vecf3 sun{0.f, 0.f, 1.f};
};

/* For the monitor shader's clip_plane: everything is drawn */
inline const Vecf4 no_clip_plane{0.f, 0.f, 0.f, 1.f};

template<typename Proxy>
surroundings_t surroundings_of(Proxy& p)
{
    /* Some maps have black fog */
    constexpr libc_types::f32 min_horizon = 0.3f;
    auto const& world  = p.template subsystem<BlamResources>().world;
    bool const  inside = p.template subsystem<RenderingParameters>().interior;
    return {
        .horizon = glm::max(
            Vecf3(inside ? world.fog.indoor_color : world.fog.outdoor_color), Vecf3(min_horizon)),
        .sun = Vecf3(world.key_lights[inside]),
    };
}

/* Needs alloc_renderer()'s RenderHooks */
void alloc_monitors(compo::EntityContainer& container);
