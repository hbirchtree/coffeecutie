#pragma once

#include <coffee/components/entity_container.h>

namespace gx {

/* Keeps what a map's loading and play keep reading in ARAM: off the disc a
 * page takes a seek. Before setup_load_eventhandlers(), to come first */
void alloc_map_staging(compo::EntityContainer& e);

} // namespace gx
