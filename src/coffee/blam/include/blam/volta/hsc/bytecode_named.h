#pragma once

#include <peripherals/libc/types.h>

namespace blam::hsc::bc {

/*! Opcodes of a script brought over from Halo 2 or 3 (common/script_program.h):
 * the language itself, then the engine functions it calls, numbered per
 * program from first_native */
enum class named : libc_types::i16
{
    invalid = -1,

    begin,
    begin_random,
    if_,
    cond,
    set_,
    and_,
    or_,
    add_,
    sub_,
    mul_,
    div_,
    min_,
    max_,
    equal,
    nequal,
    greater,
    less,
    gequals,
    lequals,
    not_,
    sleep,
    sleep_until,
    wake,
    random_range,
    real_random_range,

    first_native,
    max_opcode = 0x4000,
};

} // namespace blam::hsc::bc
