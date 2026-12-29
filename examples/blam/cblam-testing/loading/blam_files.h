#pragma once

#include <blam/volta/blam_stl.h>
#include <coffee/comp_app/file_mapper.h>
#include <coffee/components/components.h>
#include <coffee/core/files/cfiles.h>
#include <url/url.h>

#include "game_events.h"

#include <array>
#include <optional>

template<typename V>
struct BlamFiles : compo::SubsystemBase
{
    using type = BlamFiles;

    platform::url::Url map_directory;
    /*! Halo 2 and 3's own, where one is known */
    std::array<std::optional<platform::url::Url>, 2> other_directories{};

    /*! The Halo 2 or 3 map being played, while one is */
    std::optional<WorldReadyEvent> other_world{};

    std::optional<platform::url::Url>& other_directory(MapGameEvent::game_t game)
    {
        return other_directories.at(static_cast<size_t>(game) - 1);
    }

    /*! Where a game's maps are looked for: beside Halo 1's without their own.
     * The game can come from a peer, so it can be anything */
    platform::url::Url const& directory_of(MapGameEvent::game_t game)
    {
        bool const other = game == MapGameEvent::halo2 || game == MapGameEvent::halo3;
        return other && other_directory(game) ? *other_directory(game) : map_directory;
    }

    std::shared_ptr<comp_app::FileMapper::Resource> map_file;
    std::shared_ptr<comp_app::FileMapper::Resource> bitmap_file;
    std::shared_ptr<comp_app::FileMapper::Resource> sound_file;
    /* Custom Edition's loc.map, holding the tags the map only indexes */
    std::shared_ptr<comp_app::FileMapper::Resource> loc_file;
    /* The map and its companions on their way in */
    std::shared_ptr<comp_app::FileMapper::FetchSet> fetch;

    /* Stash this here, so others can reference it */
    blam::map_container<V> container;
    libc_types::u32        load_generation{0};

    /*! The netgame flags as play has them: the scenario's, as Forge moved
     *  them. The revision moves with every change */
    std::vector<blam::scn::multiplayer_flag> netgame_flags;
    libc_types::u32                          flags_revision{0};

    void reset_netgame_flags()
    {
        netgame_flags.clear();
        if(auto const* scenario = container.scenario().value_or(nullptr))
            if(auto flags = scenario->netgame.flags.data(container.magic); flags.has_value())
                netgame_flags.assign(flags.value().begin(), flags.value().end());
        flags_revision++;
    }
};
