#pragma once

#include <peripherals/libc/types.h>

#include <array>
#include <string_view>

/*! Halo 3 Xbox 360 HaloScript tables, after Assembly's
 * Formats/Halo3/H3_Scripting.xml (kornman00, Lord Zedd) */
namespace blam::elegy {

/*! Engine functions' names by opcode */
extern std::array<std::string_view, 1473> const script_function_names;

/*! Bytes of a literal's value by script_value_type_t, 0 = none */
extern std::array<libc_types::u8, 83> const script_value_type_sizes;

} // namespace blam::elegy
