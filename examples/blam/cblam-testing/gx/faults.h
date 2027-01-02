#pragma once

#include <functional>

namespace gx {

/* Before a map is opened: its pager takes the faults that are its own first */
void log_faults();
void report_memory(char const* what);

/* Bytes nothing holds, in the heap and above it */
unsigned free_memory();

/* Holds a block for an allocation that finds no room, which takes it by itself;
 * false while it is gone and there is no room for another */
bool hold_cushion();

/* What else can be given up then, on the main thread: true if it was any */
void on_no_room(std::function<bool()> give_up);

} // namespace gx
