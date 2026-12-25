#pragma once

#include <peripherals/libc/types.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <glm/glm.hpp>

#include <array>
#include <limits>
#include <utility>
#include <vector>

namespace blam_render {

using namespace libc_types;
using typing::vector_types::Vecf2;
using typing::vector_types::Vecf3;
using typing::vector_types::Veci2;

/*! Where in a shadow tile the casters are (CascadedShadowMap::footprint),
 * so that a level's hundreds of static chunks need not each be held against
 * hundreds of casters */
struct caster_grid_t
{
    static constexpr i32 cells = 32;

    explicit caster_grid_t(std::vector<Vecf3> const& casters)
    {
        for(Vecf3 const& c : casters)
        {
            low  = glm::min(low, Vecf2(c) - c.z);
            high = glm::max(high, Vecf2(c) + c.z);
        }
        for(Vecf3 const& c : casters)
        {
            auto const [from, to] = span(c);
            for(i32 y = from.y; y <= to.y; y++)
                rows[static_cast<size_t>(y)] |= mask(from.x, to.x);
        }
    }

    /* A footprint: its centre, and how far it reaches each way */
    bool touches(Vecf3 const& at) const
    {
        if(at.x + at.z < low.x || at.y + at.z < low.y || at.x - at.z > high.x || at.y - at.z > high.y)
            return false;
        auto const [from, to] = span(at);
        for(i32 y = from.y; y <= to.y; y++)
            if(rows[static_cast<size_t>(y)] & mask(from.x, to.x))
                return true;
        return false;
    }

  private:
    static u32 mask(i32 from, i32 to)
    {
        return (~0u >> (cells - 1 - (to - from))) << from;
    }

    std::pair<Veci2, Veci2> span(Vecf3 const& at) const
    {
        Vecf2 const scale = static_cast<f32>(cells) / glm::max(high - low, Vecf2(1e-6f));
        auto const  cell  = [&](Vecf2 const& v) {
            return Veci2(glm::clamp((v - low) * scale, Vecf2(0.f), Vecf2(static_cast<f32>(cells - 1))));
        };
        return {cell(Vecf2(at) - at.z), cell(Vecf2(at) + at.z)};
    }

    Vecf2                  low{std::numeric_limits<f32>::max()};
    Vecf2                  high{std::numeric_limits<f32>::lowest()};
    std::array<u32, cells> rows{};
};

} // namespace blam_render
