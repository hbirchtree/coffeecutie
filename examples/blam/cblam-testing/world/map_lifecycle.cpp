#include "map_lifecycle.h"

#include "../physics.h"
#include "../selected_version.h"
#include "audio/sounds.h"
#include "loading/blam_files.h"

#include <coffee/core/task_queue/task.h>
#include <platforms/environment.h>
#include <platforms/file.h>

#include <algorithm>
#include <fstream>

#if defined(BLAM_DIMETER)
#include <blam/dimeter/file_header.h>
#endif
#if defined(BLAM_ELEGY)
#include <blam/elegy/file_header.h>
#endif

namespace world {

void clear_objects(compo::EntityContainer& container)
{
    container.remove_entity_if([](compo::Entity const& en) { return stl_types::any_flag_of(en.tags, ObjectGC); });
    Physics::Event reset_ev{Physics::Event::Reset};
    Physics::Reset reset{};
    container.subsystem_cast<PhysicsBus>().process(reset_ev, &reset);
}

void clear_world(compo::EntityContainer& container)
{
    clear_objects(container);
    if(auto* sound_bus = container.service<comp_app::EventBus<SoundEvent>>())
    {
        SoundEvent ev{.type = SoundEvent::clear_all};
        sound_bus->inject(ev, nullptr);
    }
}

bool side_pread(char const* env)
{
    if(compile_info::platform::is_emscripten)
        return true;
    auto v = platform::env::var(env);
    return v.has_value() && v.value() == "1";
}

MapGameEvent::game_t detect_game(semantic::BytesConst const& head)
{
#if defined(BLAM_ELEGY)
    namespace el = blam::elegy;
    if(head.data && head.size >= sizeof(el::file_header_t))
    {
        auto const* header = reinterpret_cast<el::file_header_t const*>(head.data);
        if(header->valid() && header->version.value() == el::halo3_version)
            return MapGameEvent::halo3;
    }
#endif
#if defined(BLAM_DIMETER)
    /* Xbox and Vista headers share the id/version/footer positions */
    namespace dim = blam::dimeter;
    if(head.data && head.size >= sizeof(dim::file_header_xbox_t) &&
       reinterpret_cast<dim::file_header_xbox_t const*>(head.data)->valid())
        return MapGameEvent::halo2;
#endif
    return MapGameEvent::halo1;
}

static bool is_multiplayer([[maybe_unused]] semantic::BytesConst const& head, MapGameEvent::game_t game)
{
#if defined(BLAM_ELEGY)
    if(game == MapGameEvent::halo3)
        return reinterpret_cast<blam::elegy::file_header_t const*>(head.data)->map_type.value() ==
               blam::elegy::cache_type_t::multiplayer;
#endif
#if defined(BLAM_DIMETER)
    namespace dim = blam::dimeter;
    if(game == MapGameEvent::halo2)
    {
        /* Vista's has its build string further in; there Xbox's is empty */
        auto const* xbox = reinterpret_cast<dim::file_header_xbox_t const*>(head.data);
        auto const  type = !xbox->build.str().empty()
                               ? xbox->map_type
                               : reinterpret_cast<dim::file_header_vista_t const*>(head.data)->map_type;
        return blam::from_le(static_cast<i32>(type)) == static_cast<i32>(dim::cache_type_t::multiplayer);
    }
#endif
    return false;
}

std::vector<std::string> multiplayer_maps_of(compo::EntityContainer& container, MapGameEvent::game_t game)
{
    std::vector<std::string> out;
    auto const&              directory = container.subsystem_cast<BlamFiles<halo_version>>().other_directory(game);
    if(!directory)
        return out;
    auto const files = platform::file::list(*directory);
    if(files.has_error())
        return out;
    std::vector<char> head(0x3000);
    for(auto const& file : files.value())
    {
        if(!file.name.ends_with(".map"))
            continue;
        std::ifstream in(*(*directory / file.name), std::ios::binary);
        if(!in.read(head.data(), static_cast<std::streamsize>(head.size())))
            continue;
        auto const bytes = semantic::mem_chunk<const char>::ofContainer(head);
        if(detect_game(bytes) == game && is_multiplayer(bytes, game))
            out.push_back(file.name.substr(0, file.name.size() - 4));
    }
    std::ranges::sort(out);
    return out;
}

void dispatch_map_loads(compo::EntityContainer& container)
{
    container.subsystem_cast<GameEventBus>().addEventFunction<MapLoadEvent>(
        0, [&container](GameEvent& ev, MapLoadEvent* load) {
            if(!load->file || load->game)
                return;
            ev.type    = GameEvent::None;
            auto& mapper = container.subsystem_cast<comp_app::FileMapper>();
            rq::runtime_queue::Queue(
                rq::dependent_task<std::vector<char>, void>::CreateSink(
                    mapper.read_head(*load->file, 0x3000),
                    [&container, load = *load](std::vector<char>* head) mutable {
                        load.game = detect_game(semantic::mem_chunk<const char>::ofContainer(*head));
                        auto& bus = container.subsystem_cast<GameEventBus>();
                        /* Halo 1 lists its directory as it opens a map; the others here */
                        if(*load.game != MapGameEvent::halo1)
                        {
                            GameEvent              list_ev{GameEvent::MapRequestListing};
                            MapRequestListingEvent request{
                                .directory = load.file->path().dirname().url(load.file->flags),
                                .game      = *load.game,
                            };
                            bus.process(list_ev, &request);
                        }
                        GameEvent ev{GameEvent::MapLoadStart};
                        bus.process(ev, &load);
                    }))
                .assume_value();
        });
}

platform::url::Url sibling_url(MapLoadEvent const& load, std::string_view name)
{
    return (load.file->path().dirname() / std::string(name)).url(load.file->flags);
}

} // namespace world
