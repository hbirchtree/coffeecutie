/* What caching/resource_creation.cpp sets up, without GL */
#include "caching/resource_creation.h"

#include "caching/caching.h"
#include "components.h"
#include "data.h"
#include "game_events.h"
#include "world/player_spawn.h"

#include <coffee/comp_app/file_mapper.h>

void create_resources(compo::EntityContainer& e, rq::runtime_queue* background_worker)
{
    auto& resources             = e.register_subsystem_inplace<BlamResources>();
    resources.background_worker = background_worker;
    e.subsystem_cast<comp_app::FileMapper>().set_io_queue(background_worker);
    e.register_subsystem_inplace<PostProcessParameters>();
    world::move_players(e);
}

/* Nothing to keep them on */
void save_settings(compo::EntityContainer&)
{
}

std::string saved_gateway()
{
    return {};
}
