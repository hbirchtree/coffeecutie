#include "gx/map_window.h"

#include "game_events.h"
#include "loading/blam_files.h"
#include "selected_version.h"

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
            auto const&         files = e.subsystem_cast<BlamFiles<halo_version>>();
            auto const          bytes = static_cast<semantic::BytesConst>(*files.map_file);
            vmem::mapping const map{const_cast<u8*>(bytes.data), static_cast<u32>(bytes.size)};
            auto const&         header = *reinterpret_cast<blam::file_header_t const*>(bytes.data);

            u32 const tags = header.tag_index_offset;
            stage(map, "tags", tags, map.size - tags);

            auto const* scenario = finished->container->scenario().value_or(nullptr);
            if(!scenario)
                return;
            if(auto bsps = scenario->bsp_info.data(finished->container->magic); bsps.has_value() && !bsps.value().empty())
                stage(map, "bsp", bsps.value()[0].offset, bsps.value()[0].size);
        });
}

} // namespace gx
