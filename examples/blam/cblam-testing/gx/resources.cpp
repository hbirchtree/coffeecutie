/* What caching/resource_creation.cpp and ui/ui.cpp set up, without GL */
#include "caching/resource_creation.h"

#include "caching/caching.h"
#include "components.h"
#include "data.h"
#include "game_events.h"
#include "ui/ui.h"
#include "ui/ui_caching.h"
#include "ui/ui_data.h"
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

void alloc_ui_system(compo::EntityContainer& e)
{
    e.register_subsystem_inplace<ScreenText>();
    e.register_subsystem_inplace<UIEventBus>();
    e.register_subsystem_inplace<UIDataSource>();
}

void load_ui_items(compo::EntityContainer& e, MapChangedEvent<halo_version>& data)
{
    e.subsystem_cast<FontCache<halo_version>>().load_from(data.container);
    e.subsystem_cast<UIElementCache<halo_version>>().load_from(data.container);
}
