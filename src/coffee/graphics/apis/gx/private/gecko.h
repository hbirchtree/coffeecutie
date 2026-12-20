#pragma once

#include <cstddef>

/* A USB Gecko in memory card slot B: takes the log, and gdb's remote
 * protocol once gdb connects. */
namespace gexxo::gecko {

/* Whether there is one. Call first */
bool find();

/* To the log, or gdb's console while it is attached */
void write(char const* ptr, std::size_t len);

/* Every frame, and with every write: gdb connecting, or its Ctrl-C, stops the
 * program here */
void poll();

} // namespace gexxo::gecko
