#pragma once

#include "animation/model_markers.h"
#include "game_events.h"

#include <peripherals/enum/helpers.h>
#include <peripherals/libc/types.h>
#include <peripherals/stl/any_of.h>

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace world {

enum class seat_flags_t : libc_types::u32
{
    none         = 0x0,
    driver       = 0x1,
    gunner       = 0x2,
    chase        = 0x4,  /*!< Seen from behind the vehicle */
    armed        = 0x8,  /*!< The rider fires what they hold */
    needs_driver = 0x10, /*!< Only taken once the vehicle has a driver */
    offered      = 0x20, /*!< Players may take it */
};
C_FLAGS(seat_flags_t, libc_types::u32);

/*! A seat of a vehicle, whichever game's; its markers in model space */
struct vehicle_seat_t
{
    std::string                              label; /*!< Names its animations */
    seat_flags_t                             flags{seat_flags_t::none};
    std::optional<bound_marker_t>            marker;  /*!< Where the rider sits */
    std::vector<bound_marker_t>              entries; /*!< Where it is got into and out of */
    std::optional<bound_marker_t>            camera;
    std::vector<typing::vector_types::Vecf3> track; /*!< The chase camera's places, looking down to up */
    typing::vector_types::Vecf2              pitch_range{-1.5f, 1.5f};
    libc_types::f32                          reach{.9f}; /*!< wu, from the feet to an entry */
    GameTag<blam::tag_class_t::weap>         gun; /*!< What its gunner fires */
    /*! Where each of the gun's triggers fires from */
    std::array<std::vector<bound_marker_t>, 2> barrels;

    bool is(seat_flags_t flag) const
    {
        return stl_types::any_flag_of(flags, flag);
    }
};

using vehicle_seats_t = std::vector<vehicle_seat_t>;

} // namespace world
