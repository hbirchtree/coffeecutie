#pragma once

#include <peripherals/libc/types.h>

namespace blam {

/*! What an equipment tag gives whoever takes it, the same in Halo 1 and 2 */
enum class powerup_type_t : libc_types::u16
{
    none = 0,
    double_speed,
    over_shield,
    active_camouflage,
    full_spectrum_vision,
    health,
    grenade,
};

/*! A powerup and the seconds it lasts */
struct powerup_t
{
    powerup_type_t  type{powerup_type_t::none};
    libc_types::f32 time{0.f};
};

} // namespace blam
