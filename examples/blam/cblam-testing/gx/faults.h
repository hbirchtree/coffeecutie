#pragma once

namespace gx {

/* Before a map is opened: its pager takes the faults that are its own first */
void log_faults();
void report_memory(char const* what);

/* Bytes nothing holds, in the heap and above it */
unsigned free_memory();

} // namespace gx
