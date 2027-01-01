#pragma once

#include <peripherals/libc/types.h>
#include <peripherals/typing/vectors/vector_types.h>

#include <algorithm>
#include <array>
#include <vector>

/* How a projectile flies and what it does where it lands, whichever game's
 * proj says so: each game's flight_of() fills one */
namespace blam {

struct projectile_flight_t
{
    using f32   = libc_types::f32;
    using Vecf2 = typing::vector_types::Vecf2;

    enum class response_t : libc_types::u8
    {
        detonate,
        disappear,
        overpenetrate,
        attach,
        reflect,
    };

    enum class timer_starts_t : libc_types::u8
    {
        immediately,
        after_first_bounce,
        after_first_bounce_off_floor,
        when_at_rest,
    };

    /*! What happens on hitting a material */
    struct material_t
    {
        response_t response{response_t::detonate};
        /*! Takes over from `response` where the conditions below hold;
         * none without any */
        response_t potential{response_t::detonate};
        bool       conditional{false};
        bool       only_units{false};
        bool       never_units{false};
        f32        skip_fraction{0.f}; /*!< How often it does not */
        Vecf2      angle{0.f};         /*!< To the surface's normal, radians */
        Vecf2      velocity{0.f};      /*!< World units per second */
        f32        parallel_friction{0.f};
        f32        perpendicular_friction{0.f};
        bool       listed{true}; /*!< The tag says so itself */
    };

    f32                     gravity{0.f};          /*!< Of the world's */
    f32                     initial_velocity{0.f}; /*!< World units per second */
    f32                     final_velocity{0.f};
    f32                     maximum_range{0.f};
    f32                     guided_velocity{0.f}; /*!< Radians per second */
    Vecf2                   timer{0.f};           /*!< Seconds to detonation */
    timer_starts_t          timer_starts{timer_starts_t::immediately};
    bool                    oriented{false}; /*!< Points along its velocity */
    std::vector<material_t> materials;       /*!< By the game's material index */
    material_t              unknown;         /*!< On any other material */

    /*! Sets what material `index` does, and leaves room for those before it */
    void list(size_t index, material_t const& material)
    {
        if(index >= materials.size())
            materials.resize(index + 1, material_t{.listed = false});
        materials[index] = material;
    }

    /*! Materials the tag leaves out answer as their nearest listed parent
     * (`parents`, by material, -1 at a root), else as the first */
    void inherit(std::vector<libc_types::i32> const& parents)
    {
        if(materials.empty())
            return;
        materials.resize(std::max(materials.size(), parents.size()), material_t{.listed = false});
        auto const own = materials;
        for(size_t i = 0; i < own.size(); i++)
        {
            size_t at = i;
            for(size_t depth = 0; !own[at].listed && depth < parents.size(); depth++)
                at = at < parents.size() && parents[at] >= 0 ? static_cast<size_t>(parents[at]) : 0;
            materials[i] = own[at];
        }
        unknown = materials[0];
    }

    material_t const& on(libc_types::i32 material) const
    {
        return material >= 0 && static_cast<size_t>(material) < materials.size() ? materials[static_cast<size_t>(material)]
                                                                                   : unknown;
    }
};

/*! A projectile's material effects (foot), by its response; the same slots
 * in Halo 2 and 3 */
enum class landing_effect_t : libc_types::u8
{
    detonate = 15,
    fizzle,
    overpenetrate,
    attach,
    bounce,
    bounce_dud,
    fizzle_ricochet,
};

inline constexpr std::array landing_effects{
    landing_effect_t::detonate,
    landing_effect_t::fizzle,
    landing_effect_t::overpenetrate,
    landing_effect_t::attach,
    landing_effect_t::bounce,
    landing_effect_t::bounce_dud,
    landing_effect_t::fizzle_ricochet,
};

/*! A grenade that can be carried: its tags' ids and how many */
struct grenade_kind_t
{
    libc_types::u32 equipment{0xFFFFFFFF};
    libc_types::u32 projectile{0xFFFFFFFF};
    libc_types::u32 throwing_effect{0xFFFFFFFF};
    libc_types::u16 most{0};
};

} // namespace blam
