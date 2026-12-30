#pragma once

namespace gx {

/* Before a map is opened: its pager takes the faults that are its own first */
void log_faults();
void report_memory(char const* what);

} // namespace gx
