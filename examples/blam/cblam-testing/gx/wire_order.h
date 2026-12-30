#pragma once

#include <peripherals/libc/types.h>

namespace gx {

/*! Turns a message between BlamGraphics peers from the wire's little-endian
 *  to our order, in place; false if it isn't one we know, or is cut short */
bool from_wire(void* message, libc_types::u32 size);
/*! And back, for one of our own */
bool to_wire(void* message, libc_types::u32 size);

} // namespace gx
