#pragma once

#include "api.h"

#include <coffee/components/subsystem.h>

namespace gaf {

struct system
    : api
    , compo::SubsystemBase
{
    using type = system;
};

} // namespace gaf
