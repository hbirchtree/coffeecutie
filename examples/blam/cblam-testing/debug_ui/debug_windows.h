#pragma once

#include <atomic>

/* Debug windows give way while a local seat plays in its body; set by
 * BlamDebugUi each frame */
inline std::atomic_bool debug_windows_hidden{false};
