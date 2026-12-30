#include "gx/map_window.h"

#include "game_events.h"
#include "loading/blam_files.h"
#include "selected_version.h"

#include <oaf/api_system.h>
#include <platforms/gekko/paged_mmap.h>

namespace gx {

namespace vmem = platform::file::gekko::vmem;

static void stage(vmem::mapping const& map, char const* what, u32 offset, u32 size)
{
    bool const ok = vmem::stage(map, offset, size);
    fmt::print("{}: {} KiB {}, {} KiB of ARAM left\n", what, size / 1024, ok ? "staged" : "left on the disc", vmem::aram_free() / 1024);
}

void alloc_map_staging(compo::EntityContainer& e)
{
    e.subsystem_cast<GameEventBus>().addEventFunction<MapLoadFinishedEvent<halo_version>>(
        0, [&e](GameEvent&, MapLoadFinishedEvent<halo_version>* finished) {
            // The map first, sounds take what is left
            auto& audio = e.subsystem_cast<oaf::system>();
            audio.lend_aram(0);

            auto const&         files = e.subsystem_cast<BlamFiles<halo_version>>();
            auto const          bytes = static_cast<semantic::BytesConst>(*files.map_file);
            vmem::mapping const map{const_cast<u8*>(bytes.data), static_cast<u32>(bytes.size)};
            auto const&         header = *reinterpret_cast<blam::file_header_t const*>(bytes.data);

            u32 const tags = header.tag_index_offset;
            u32 bsp = 0, bsp_size = 0;
            if(auto const* scenario = finished->container->scenario().value_or(nullptr))
                if(auto bsps = scenario->bsp_info.data(finished->container->magic); bsps.has_value() && !bsps.value().empty())
                {
                    bsp      = bsps.value()[0].offset;
                    bsp_size = bsps.value()[0].size;
                }
            /* A campaign level's come to more than there is */
            if(map.size - tags + bsp_size > vmem::aram_free() && vmem::cache(map))
            {
                u32 const bsp_kept = vmem::warm(map, bsp, bsp_size), tags_kept = vmem::warm(map, tags, map.size - tags);
                fmt::print("ARAM as a cache: {} of {} KiB of bsp, {} of {} KiB of tags\n", bsp_kept / 1024, bsp_size / 1024,
                    tags_kept / 1024, (map.size - tags) / 1024);
                return;
            }
            stage(map, "tags", tags, map.size - tags);
            if(bsp_size)
                stage(map, "bsp", bsp, bsp_size);
            audio.lend_aram(vmem::aram_free());
        });
}

} // namespace gx
