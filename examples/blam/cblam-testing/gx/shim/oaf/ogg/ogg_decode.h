#pragma once

#include "../api.h"

#include <chrono>

namespace gaf::decode::ogg {

/* Xbox maps have no Ogg Vorbis */
struct decoder
{
    using time_t = std::optional<std::chrono::system_clock::duration>;

    bool decode(gsl::span<const char> const&, time_t, time_t, buffer_t&)
    {
        return false;
    }
};

} // namespace gaf::decode::ogg
