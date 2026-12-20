#include "cursed.h"

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>
#include <coffee/components/subsystem.h>

#include "../../rs/terrain/cache_detect.h"
#include "coffee/graphics/apis/gleam/rhi.h"
#include "coffee/graphics/apis/gleam/rhi_buffer.h"
#include "coffee/graphics/apis/gleam/rhi_compat.h"
#include "coffee/graphics/apis/gleam/rhi_draw_command.h"
#include "coffee/graphics/apis/gleam/rhi_program.h"
#include "coffee/graphics/apis/gleam/rhi_submit.h"
#include "coffee/graphics/apis/gleam/rhi_system.h"
#include "coffee/graphics/apis/gleam/rhi_texture.h"
#include "coffee/graphics/apis/gleam/rhi_vertex.h"
#include "components.h"
#include "crunched/loading_screen.h"
#include "loading/blam_files.h"
#include "network/networking.h"
#include "data.h"
#include "entity_container.h"
#include "peripherals/concepts/graphics_api.h"
#include "peripherals/semantic/chunk.h"
#include "peripherals/semantic/enum/data_types.h"
#include "peripherals/typing/enum/graphics/shader_stage.h"
#include "physics.h"
#include "render/rendering.h"
#include "selected_version.h"
#include "caching/resource_creation.h"
#include "types.h"
#include <coffee/core/task_queue/task.h>

#if defined(FEATURE_ENABLE_BULLET3)
#include <BulletCollision/CollisionShapes/btBvhTriangleMeshShape.h>
#include <BulletCollision/CollisionShapes/btTriangleIndexVertexArray.h>
#endif

#if defined(FEATURE_ENABLE_ImGui)
#include "debug_ui/debug_windows.h"
#include <imgui.h>
#endif

#include <map>
#include <set>

namespace cursed {

using RS2CacheLoaderManifest = compo::SubsystemManifest<
    compo::type_list_t<PlayerCamera, PlayerInfo, Model>,
    compo::type_list_t<
        BlamResources,
        GameEventBus,
        NetworkState const,
        LoadingStatus const,
        BlamFiles<halo_version>>,
    compo::empty_list_t>;

struct RS2CacheLoader
    : public compo::RestrictedSubsystem<RS2CacheLoader, RS2CacheLoaderManifest>
    , RenderHook
{
    using Proxy = compo::proxy_of<RS2CacheLoaderManifest>;
    using type  = RS2CacheLoader;

    RS2CacheLoader(
        gfx::api&                                       api,
        PhysicsBus&                                     physics,
        compo::EntityRef<compo::EntityContainer> const& entity,
        std::string const&                              cache_path)
        : api(api)
        , physics(physics)
        , world_entity(entity)
        , loader(cache_path)
    {
        this->priority = 3080;
        /* The RS2 world lies far outside the Halo section's box */
        Physics::Event open{.type = Physics::Event::OpenBounds};
        physics.process(open, nullptr);
        for(auto* vao : {&region_vao, &portal_vao})
        {
            auto& array = *vao;
            array = api.alloc_vertex_array();
            array->alloc();
            array->add(
                gfx::vertex_attribute{
                    .index = 0,
                    .value =
                        {
                            .offset = 0,
                            .stride = sizeof(rs2::Vertex),
                            .count  = 3,
                        },
                });
            array->add(
                gfx::vertex_attribute{
                    .index = 1,
                    .value =
                        {
                            .offset = sizeof(f32) * 3 + sizeof(u8) * 4,
                            .stride = sizeof(rs2::Vertex),
                            .count  = 2,
                        },
                });
            array->add(
                gfx::vertex_attribute{
                    .index = 2,
                    .value =
                        {
                            .offset = sizeof(f32) * 3,
                            .stride = sizeof(rs2::Vertex),
                            .count  = 4,
                            .type   = semantic::type_t::u8,
                            .flags =
                                gfx::vertex_attribute::attribute_flags::packed |
                                gfx::vertex_attribute::attribute_flags::normalized,
                        },
                });
            array->set_attribute_names({
                {"position", 0},
                {"texcoord", 1},
                {"color", 2},
            });
        }

        vertex_buf = api.alloc_buffer(
            gfx::buffers::vertex,
            semantic::RSCA::ReadWrite | semantic::RSCA::Persistent);
        element_buf = api.alloc_buffer(
            gfx::buffers::element,
            semantic::RSCA::ReadWrite | semantic::RSCA::Persistent);

        vertex_buf->alloc();
        element_buf->alloc();
        vertex_buf->commit(64 * 1024 * 1024);
        element_buf->commit(32 * 1024 * 1024);

        region_vao->set_buffer(gfx::buffers::vertex, vertex_buf, 0);
        region_vao->set_buffer(gfx::buffers::element, element_buf);

        region_tex = std::make_shared<gfx::compat::texture_2da_t>(
            &api, PixDesc(pix_fmt::RGBA8), 1);
        region_tex->alloc(size_3d<u32>{128, 128, 64});
        region_sampler = region_tex->sampler();
        region_sampler->alloc();

        // Region building happens on a dedicated worker thread; the worker
        // owns all rs2::RegionLoader access (it is not thread-safe).
        // Results are marshalled back to this (the GPU) thread's queue.
        worker = rq::runtime_queue::CreateNewThreadQueue("RS2::Loader")
                     .value();
        on_built = rq::runtime_queue::BindToQueue(
            std::function<void(std::shared_ptr<RegionData>)>(
                [this](std::shared_ptr<RegionData> data) {
                    integrate_region(std::move(data));
                }));
#if defined(FEATURE_ENABLE_BULLET3)
        // Worker built a ready collision shape; hand it to the physics
        // system on the main thread if the region is still wanted.
        on_physics_built = rq::runtime_queue::BindToQueue(
            std::function<void(std::shared_ptr<PhysicsRegion>)>(
                [this](std::shared_ptr<PhysicsRegion> region) {
                    u64 k = region_key(region->coord.x, region->coord.y);
                    if(!wanted_physics(region->coord) || physics_bodies.contains(k))
                        return; // moved on while building, or built again for drawing
                    physics_bodies.insert(k);
                    Physics::Event event{
                        .type = Physics::Event::BodyCreationPrebuilt};
                    this->physics.process(event, region->body.get());
                }));

        // Map links become sensor boxes (their footprint AABB) that follow
        // the resident ring; find_links() scans every region's placements,
        // so it runs once on the worker before any region build.
        on_links = rq::runtime_queue::BindToQueue(
            std::function<void(std::shared_ptr<std::vector<rs2::MapLink>>)>(
                [this](std::shared_ptr<std::vector<rs2::MapLink>> found) {
                    links = std::move(*found);
                    cDebug("RS2: {} map links", links.size());
                    sync_link_bodies();
                }));
        rq::runtime_queue::QueueImmediate(
            worker,
            rq::detail::duration(),
            [this] {
                on_links(
                    std::make_shared<std::vector<rs2::MapLink>>(
                        loader.find_links()));
            })
            .assume_value();

        // Touching a link's sensor box: resolve and log it (teleporting is
        // a game decision, e.g. on interact). Fires every frame while
        // overlapping, so edge-detect on the link id.
        physics.addEventFunction<Physics::Overlap>(
            0, [this](Physics::Event&, Physics::Overlap* overlap) {
                u64 id = overlap->entity_id_1 & link_body_bit
                             ? overlap->entity_id_1
                         : overlap->entity_id_2 & link_body_bit
                             ? overlap->entity_id_2
                             : 0;
                if(!id || id == last_overlap_link)
                    return;
                size_t idx = size_t(id & ~link_body_bit);
                if(idx >= links.size())
                    return;
                last_overlap_link = id;
                auto const& l     = links[idx];
                cDebug(
                    "RS2: link overlap: {} '{}' [{}] ({},{},{}) -> "
                    "({},{},{})",
                    l.name,
                    l.action,
                    rs2::to_string(l.kind),
                    l.from_x,
                    l.from_y,
                    l.from_plane,
                    l.to_x,
                    l.to_y,
                    l.to_plane);
            });
#endif

        region_program = api.alloc_program();
        {
            create_program(
                api,
                shader_pair_t{
                    .vertex_file   = "rs2",
                    .fragment_file = "rs2",
                    .shader        = region_program,
                });
            // auto vert_shader = api.alloc_shader(std::string_view());
            // auto frag_shader = api.alloc_shader(std::string_view());
            // region_program->add(gfx::program_t::stage_t::Vertex,
            // vert_shader);
            // region_program->add(gfx::program_t::stage_t::Fragment,
            // frag_shader); if(auto compile = region_program->compile();
            // compile.has_error())
            //     cWarning("Failed to compile cursed program: {}",
            //     compile.error());
            // else
            //     cDebug("Cursed program state: {}", compile.value());
        }
    }

    struct RegionData
    {
        Veci2 coord{};
        // one mesh per material (rs2::repack_by_material over all planes,
        // terrain + loc chunks) → one draw per material per region
        std::vector<rs2::Mesh> meshes;
    };

#if defined(FEATURE_ENABLE_BULLET3)
    // A collision shape built on the worker thread (BVH build included),
    // ready for the physics system to adopt on the main thread.
    struct PhysicsRegion
    {
        Veci2                                          coord{};
        std::shared_ptr<Physics::BodyCreationPrebuilt> body;
    };
#endif

    // First-fit range allocator with coalescing free — buffers become a
    // pool of per-region slots so a new region only writes its own range.
    struct Range
    {
        u32 offset{}, size{};
    };

    struct RangeAllocator
    {
        explicit RangeAllocator(u32 capacity)
            : free_list{{0, capacity}}
        {
        }

        std::optional<u32> alloc(u32 size)
        {
            for(auto it = free_list.begin(); it != free_list.end(); ++it)
                if(it->size >= size)
                {
                    u32 offset = it->offset;
                    it->offset += size;
                    it->size -= size;
                    if(it->size == 0)
                        free_list.erase(it);
                    return offset;
                }
            return std::nullopt;
        }

        void free(Range r)
        {
            // insert sorted by offset, merge with neighbours
            auto it = std::lower_bound(
                free_list.begin(),
                free_list.end(),
                r.offset,
                [](Range const& a, u32 off) { return a.offset < off; });
            it = free_list.insert(it, r);
            if(auto next = it + 1;
               next != free_list.end() && it->offset + it->size == next->offset)
            {
                it->size += next->size;
                free_list.erase(next);
            }
            if(it != free_list.begin())
            {
                auto prev = it - 1;
                if(prev->offset + prev->size == it->offset)
                {
                    prev->size += it->size;
                    free_list.erase(it);
                }
            }
        }

        std::vector<Range> free_list;
    };

    struct ResidentRegion
    {
        std::shared_ptr<RegionData>            data;
        Range                                  vrange{}, erange{};
        std::vector<gfx::draw_command::data_t> draws;
        std::vector<i32> draw_textures{}; // per draw: texture id, -1 = flat
    };

    static u64 region_key(i32 rx, i32 ry)
    {
        return u64(u32(rx)) << 32 | u32(ry);
    }

    static bool in_ring(Veci2 coord, Veci2 center)
    {
        return std::abs(coord.x - center.x) <= 1 &&
               std::abs(coord.y - center.y) <= 1;
    }

    static bool in_rings(Veci2 coord, std::vector<Veci2> const& centers)
    {
        return std::ranges::any_of(centers, [coord](Veci2 c) { return in_ring(coord, c); });
    }

    /* Drawn: around the local views. Collided with: around everyone this
     * peer simulates, so a server holds the ground under remote players */
    bool wanted_draw(Veci2 coord) const
    {
        return in_rings(coord, draw_centers);
    }
    bool wanted_physics(Veci2 coord) const
    {
        return in_rings(coord, physics_centers);
    }

    // Main thread: evict regions outside the wanted rings, request missing
    // ones from the worker. Already-resident regions are untouched — a border
    // cross only builds the new row/column.
    void request_wanted()
    {
        bool dirty = false;
        for(auto it = resident.begin(); it != resident.end();)
            if(!wanted_draw(it->second.data->coord))
            {
                // free the GPU slots; no data movement
                vertex_alloc.free(it->second.vrange);
                element_alloc.free(it->second.erange);
                it    = resident.erase(it);
                dirty = true;
            } else
                ++it;

#if defined(FEATURE_ENABLE_BULLET3)
        // evict physics bodies of regions leaving the ring
        for(auto it = physics_bodies.begin(); it != physics_bodies.end();)
        {
            Veci2 coord{i32(*it >> 32), i32(u32(*it))};
            if(!wanted_physics(coord))
            {
                Physics::Event       event{.type = Physics::Event::BodyRemoval};
                Physics::BodyRemoval removal{.entity_id = *it};
                physics.process(event, &removal);
                it = physics_bodies.erase(it);
            } else
                ++it;
        }

        sync_link_bodies();
#endif

        std::set<u64> wanted;
        for(auto const* centers : {&draw_centers, &physics_centers})
            for(auto c : *centers)
                for(i32 x = c.x - 1; x <= c.x + 1; ++x)
                    for(i32 y = c.y - 1; y <= c.y + 1; ++y)
                        wanted.insert(region_key(x, y));
        for(u64 const k : wanted)
            {
                i32 const x = i32(k >> 32), y = i32(u32(k));
                bool const draw_missing = wanted_draw({x, y}) && !resident.contains(k);
#if defined(FEATURE_ENABLE_BULLET3)
                bool const physics_missing = wanted_physics({x, y}) && !physics_bodies.contains(k);
#else
                bool const physics_missing = false;
#endif
                if((!draw_missing && !physics_missing) || pending.contains(k))
                    continue;
                pending.insert(k);
                auto queued = rq::runtime_queue::QueueImmediate(
                    worker, rq::detail::duration(), [this, x, y] {
                        // worker thread: sole owner of `loader`. Build all
                        // planes, then regroup into one mesh per material
                        // so the GPU thread gets batch-ready geometry.
                        std::vector<rs2::RegionGeometry> planes;
                        for(auto plane : stl_types::range<>(
                                loader.kind() != rs::CacheKind::rsc ? 4 : 3))
                            if(auto region = loader.load(x, y, plane))
                                planes.push_back(std::move(region.value()));

                        std::vector<rs2::Mesh const*> parts;
                        for(auto const& plane : planes)
                        {
                            parts.push_back(&plane.terrain);
                            for(auto const& chunk : plane.locs)
                                parts.push_back(&chunk);
                            parts.push_back(&plane.clip);
                        }

                        auto data   = std::make_shared<RegionData>();
                        data->coord = {x, y};
                        data->meshes =
                            rs2::repack_by_material<std::pair<rs2::i32, bool>>(
                                parts,
                                rs2::sorting_method::by_material,
                                rs2::filter_method::renderable);
                        on_built(std::move(data));

#if defined(FEATURE_ENABLE_BULLET3)
                        // Collision set: collidable triangles only, chunked
                        // for u16, scaled into engine space. The BVH build
                        // (the expensive part) happens HERE on the worker;
                        // the main thread only wraps it in a rigid body.
                        auto physics_data    = std::make_shared<RegionData>();
                        physics_data->coord  = {x, y};
                        physics_data->meshes = rs2::repack_by_material<size_t>(
                            parts,
                            rs2::sorting_method::by_u16_chunk,
                            rs2::filter_method::collidable_only);
                        for(auto& mesh : physics_data->meshes)
                        {
                            for(auto& vert : mesh.vertices)
                            {
                                vert.x /= world_scale;
                                vert.y /= world_scale;
                                vert.z /= world_scale;
                            }
                        }

                        u32 phys_tris = 0;
                        for(auto const& mesh : physics_data->meshes)
                            phys_tris += mesh.indices.size() / 3;
                        if(phys_tris > 0)
                        {
                            auto body = std::make_shared<
                                Physics::BodyCreationPrebuilt>();
                            body->entity_id = region_key(x, y);
                            body->mesh_iface =
                                std::make_unique<btTriangleIndexVertexArray>();
                            for(auto const& mesh : physics_data->meshes)
                            {
                                btIndexedMesh part;
                                part.m_numTriangles = mesh.indices.size() / 3;
                                part.m_triangleIndexBase =
                                    reinterpret_cast<const unsigned char*>(
                                        mesh.indices.data());
                                part.m_triangleIndexStride = sizeof(u16) * 3;
                                part.m_numVertices = mesh.vertices.size();
                                part.m_vertexBase =
                                    reinterpret_cast<const unsigned char*>(
                                        mesh.vertices.data());
                                part.m_vertexStride = sizeof(rs2::Vertex);
                                part.m_vertexType   = PHY_FLOAT;
                                part.m_indexType    = PHY_SHORT;
                                body->mesh_iface->addIndexedMesh(
                                    part, PHY_SHORT);
                            }
                            body->shape =
                                std::make_unique<btBvhTriangleMeshShape>(
                                    body->mesh_iface.get(), true);
                            // spans above point into these meshes
                            body->keep_alive = physics_data;

                            auto payload   = std::make_shared<PhysicsRegion>();
                            payload->coord = {x, y};
                            payload->body  = std::move(body);
                            on_physics_built(std::move(payload));
                        }
#endif
                    });
                if(queued.has_error())
                    pending.erase(k);
            }

        if(dirty)
            refresh_draws();
    }

#if defined(FEATURE_ENABLE_BULLET3)
    // Main thread: keep one static sensor box per map link whose from-tile
    // lies in the resident ring — created/removed as the ring moves, same
    // lifecycle as the region collision meshes. The box is the link's
    // footprint AABB scaled into engine space.
    void sync_link_bodies()
    {
        for(size_t i = 0; i < links.size(); ++i)
        {
            auto const& l = links[i];
            Veci2       coord{
                l.from_x / rs2::REGION_SIZE, l.from_y / rs2::REGION_SIZE};
            u64  id   = link_body_bit | u64(i);
            bool want = wanted_physics(coord);
            bool have = link_bodies.contains(id);
            if(want == have)
                continue;
            if(want)
            {
                Vecf3 half{
                    (l.aabb_max[0] - l.aabb_min[0]) / (2.f * world_scale),
                    (l.aabb_max[1] - l.aabb_min[1]) / (2.f * world_scale),
                    (l.aabb_max[2] - l.aabb_min[2]) / (2.f * world_scale)};
                Vecf3 center{
                    (l.aabb_min[0] + l.aabb_max[0]) / (2.f * world_scale),
                    (l.aabb_min[1] + l.aabb_max[1]) / (2.f * world_scale),
                    (l.aabb_min[2] + l.aabb_max[2]) / (2.f * world_scale)};
                Physics::Event event{.type = Physics::Event::BodyCreationShape};
                Physics::BodyCreationShape create{
                    .entity_id = id,
                    // bodies get m_world_basis (+90° about X) applied, so
                    // local y/z half-extents swap to stay world-aligned
                    .scale    = {half.x, half.z, half.y},
                    .position = center,
                    .mass     = 0,
                    .shape    = Physics::BodyCreationShape::Box,
                    .sensor   = true,
                };
                physics.process(event, &create);
                link_bodies.insert(id);
            } else
            {
                Physics::Event       event{.type = Physics::Event::BodyRemoval};
                Physics::BodyRemoval removal{.entity_id = id};
                physics.process(event, &removal);
                link_bodies.erase(id);
            }
        }
    }
#endif

    // Main (GPU) thread, via on_built: adopt a finished region if it is
    // still wanted, upload it into its own slots, refresh the draw list.
    void integrate_region(std::shared_ptr<RegionData> data)
    {
        u64 k = region_key(data->coord.x, data->coord.y);
        pending.erase(k);
        if(!wanted_draw(data->coord))
            return; // moved on while building, or only collided with — drop it
        if(data->meshes.empty())
            return; // not in the map index (ocean)

        // total size over all material meshes of the region
        u32 vcount = 0, ecount = 0;
        for(auto const& mesh : data->meshes)
        {
            vcount += mesh.vertices.size();
            ecount += mesh.indices.size();
        }
        if(ecount == 0)
            return;

        auto voff = vertex_alloc.alloc(vcount);
        auto eoff = element_alloc.alloc(ecount);
        if(!voff || !eoff)
        {
            if(voff)
                vertex_alloc.free({*voff, vcount});
            if(eoff)
                element_alloc.free({*eoff, ecount});
            cWarning(
                "RS2: out of buffer space for region {},{} "
                "({} verts, {} indices)",
                data->coord.x,
                data->coord.y,
                vcount,
                ecount);
            return;
        }

        ResidentRegion region{
            .data   = std::move(data),
            .vrange = {*voff, vcount},
            .erange = {*eoff, ecount},
        };

        // upload ONLY this region's ranges — resident regions untouched.
        // Map JUST this region's byte ranges: a whole-buffer map/unmap is
        // not guaranteed to preserve unwritten contents (write-oriented
        // maps may hand back scratch memory), which progressively
        // corrupted previously-uploaded regions — geometry vanished as
        // later regions integrated. We fully overwrite the mapped ranges,
        // so scratch semantics are safe here.
        auto verts = vertex_buf->map<rs2::Vertex>(
            size_t(region.vrange.offset) * sizeof(rs2::Vertex),
            size_t(region.vrange.size) * sizeof(rs2::Vertex));
        auto elements = element_buf->map<u16>(
            size_t(region.erange.offset) * sizeof(u16),
            size_t(region.erange.size) * sizeof(u16));
        // vptr/eptr are GLOBAL buffer positions (for the draw records);
        // the mapped spans are range-local, so copies index from 0.
        u32 vptr = region.vrange.offset, eptr = region.erange.offset;
        u32 vloc = 0, eloc = 0;
        for(auto const& mesh : region.data->meshes)
        {
            if(mesh.indices.empty())
                continue;
            region.draws.push_back({
                .elements =
                    {
                        .count         = static_cast<u32>(mesh.indices.size()),
                        .offset        = eptr * sizeof(u16),
                        .vertex_offset = vptr,
                        .type          = semantic::type_t::u16,
                    },
            });
            region.draw_textures.push_back(
                mesh.tri_texture.empty() ? -1 : mesh.tri_texture.front());
            std::copy(
                mesh.vertices.begin(),
                mesh.vertices.end(),
                verts.begin() + vloc);
            std::copy(
                mesh.indices.begin(),
                mesh.indices.end(),
                elements.begin() + eloc);
            vptr += mesh.vertices.size();
            eptr += mesh.indices.size();
            vloc += mesh.vertices.size();
            eloc += mesh.indices.size();
        }
        for(auto tex : region.draw_textures)
        {
            if(tex == -1)
                continue;
            auto tex_data_ = loader.texture_sprite(tex);
            if(!tex_data_)
                continue;
            auto tex_data = *tex_data_;
            region_tex->upload(
                std::move(tex_data.rgba),
                Veci3{0, 0, tex},
                size_3d<i32>{tex_data.width, tex_data.height, 1});
        }
        vertex_buf->unmap();
        element_buf->unmap();

        resident.emplace(k, std::move(region));

        // A/B probe: re-upload EVERY resident region after integrating.
        // If the world stops vanishing with this on, buffer contents do
        // not survive map/unmap cycles and slot-writes are invalid.
        if(std::getenv("RS2_REWRITE_ALL"))
        {
            auto va = vertex_buf->map<rs2::Vertex>(0);
            auto ea = element_buf->map<u16>(0);
            for(auto const& [rk, rr] : resident)
            {
                u32 vp = rr.vrange.offset, ep = rr.erange.offset;
                for(auto const& mesh : rr.data->meshes)
                {
                    if(mesh.indices.empty())
                        continue;
                    std::copy(
                        mesh.vertices.begin(),
                        mesh.vertices.end(),
                        va.begin() + vp);
                    std::copy(
                        mesh.indices.begin(),
                        mesh.indices.end(),
                        ea.begin() + ep);
                    vp += mesh.vertices.size();
                    ep += mesh.indices.size();
                }
            }
            vertex_buf->unmap();
            element_buf->unmap();
        }

        refresh_draws();
    }

    // Main (GPU) thread: draw list = concatenation of per-region draws,
    // with a parallel per-draw texture id list. No buffer traffic.
    void refresh_draws()
    {
        region_draws.clear();
        region_draw_textures.clear();
        for(auto const& [k, region] : resident)
        {
            region_draws.insert(
                region_draws.end(), region.draws.begin(), region.draws.end());

            region_draw_textures.insert(
                region_draw_textures.end(),
                region.draw_textures.begin(),
                region.draw_textures.end());
        }
        u32 instance_offset = 0;
        for(auto& draw : region_draws)
        {
            draw.instances = {
                .count  = 1,
                .offset = instance_offset++,
            };
        }
        cDebug(
            "RS2: {} resident regions ({} pending), {} draws",
            resident.size(),
            pending.size(),
            region_draws.size());
    }

    Vecf2 to_rs2(Vecf2 world_pos)
    {
        return world_scale * world_pos;
    }

    Veci2 to_rs2_region(Vecf2 world_pos)
    {
        // RS2 world is +x east, +y north, z-up — same handedness as the
        // engine, no flip. floor() so slightly-negative positions don't
        // round toward region 0.
        auto rs_space = to_rs2(world_pos);
        return Veci2(
            i32(std::floor(rs_space.x / 8192.f)),
            i32(std::floor(rs_space.y / 8192.f)));
    }

    bool main_thread_only() const override
    {
        return true;
    }

    virtual void start_restricted(Proxy& p, time_point const&) final
    {
        place_portals(p);
        update_centers(p);
        PlayerCamera* camera{};
        for(auto e : p.select<PlayerCamera, PlayerInfo>())
        {
            auto const& [cam, info] = e.components();
            if(info.seat_idx != 0)
                continue;
            camera = &cam;
            break;
        }

        if(!camera)
            return;

        auto current_region = Veci2{last_region.x, last_region.y};
#if defined(FEATURE_ENABLE_ImGui)
        if(!debug_windows_hidden)
        {
            if(ImGui::Begin("Cursed Control"))
            {
                // ImGui::InputFloat("World scale", &world_scale);
                ImGui::SliderInt2("Region coords", &current_region.x, 0, 100);
                {
                    auto const& pos = camera->camera.position;
                    ImGui::Text(
                        "World position: (%f, %f, %f)", pos.x, pos.y, pos.z);
                }
                {
                    auto pos = camera->camera.position * world_scale;
                    ImGui::Text(
                        "Runescape space: (%f, %f, %f)", pos.x, pos.y, pos.z);
                }
                ImGui::Text(
                    "Resident regions: %zu (%zu pending)",
                    resident.size(),
                    pending.size());
                if(!resident.empty() &&
                   !resident.begin()->second.data->meshes.empty() &&
                   !resident.begin()->second.data->meshes[0].vertices.empty())
                {
                    auto const& v =
                        resident.begin()->second.data->meshes[0].vertices[0];
                    Vecf3 probe_pos = {v.x, v.y, v.z};
                    ImGui::Text(
                        "Probe position: (%f, %f, %f)",
                        probe_pos.x,
                        probe_pos.y,
                        probe_pos.z);
                    if(ImGui::Button("Warp to probe"))
                    {
                        GameEvent           ev{GameEvent::PlayerTeleport};
                        PlayerTeleportEvent teleport{
                            .seat_idx = 0,
                            .position = probe_pos / world_scale,
                        };
                        p.subsystem<GameEventBus>().process(ev, &teleport);
                    }
                }
                if(ImGui::Button("Lumbridge teleport"))
                {
                    GameEvent           ev{GameEvent::PlayerTeleport};
                    PlayerTeleportEvent teleport{
                        .seat_idx = 0,
                        .position = Vecf3{412000, 412000, 1000} / world_scale,
                    };
                    p.subsystem<GameEventBus>().process(ev, &teleport);
                }
                if(ImGui::Button("Varrock teleport"))
                {
                    GameEvent           ev{GameEvent::PlayerTeleport};
                    PlayerTeleportEvent teleport{
                        .seat_idx = 0,
                        .position = Vecf3{411320, 438290, 1000} / world_scale,
                    };
                    p.subsystem<GameEventBus>().process(ev, &teleport);
                }
                if(ImGui::Button("Falador teleport"))
                {
                    GameEvent           ev{GameEvent::PlayerTeleport};
                    PlayerTeleportEvent teleport{
                        .seat_idx = 0,
                        .position = Vecf3{379550, 432380, 1000} / world_scale,
                    };
                    p.subsystem<GameEventBus>().process(ev, &teleport);
                }
                if(ImGui::Button("Ardougne teleport"))
                {
                    GameEvent           ev{GameEvent::PlayerTeleport};
                    PlayerTeleportEvent teleport{
                        .seat_idx = 0,
                        .position = Vecf3{340500, 423000, 1000} / world_scale,
                    };
                    p.subsystem<GameEventBus>().process(ev, &teleport);
                }
                if(ImGui::Button("Spawn physics probe"))
                {
                    Physics::Event event{.type = Physics::Event::ProbeHere};
                    physics.process(event, nullptr);
                }
            }
            ImGui::End();
        }
#endif

        last_region = to_rs2_region(camera->camera.position);
    }

    using flag_t = blam::scn::multiplayer_flag;

    /* Solid ground under a point: `body` is the region's, or 0 for the map */
    std::optional<Vecf3> ground(Vecf2 at, f32 from, u64 body)
    {
        Physics::Event   ev{.type = Physics::Event::Raycast};
        Physics::Raycast ray{.from = {at, from}, .to = {at, from - 30.f}};
        physics.process(ev, &ray);
        return ray.hit && ray.entity_id == body ? std::optional{ray.point} : std::nullopt;
    }

    /* Blood Gulch has a portal to Lumbridge, and Lumbridge one back: pairs of
     * the map's own teleporter flags, so players go through, the server checks
     * and Forge moves them as it does those */
    void place_portals(Proxy& p)
    {
        if(p.template subsystem<LoadingStatus const>().loaded_map != LoadingStatus::loaded)
            return;
        auto& files = p.template subsystem<BlamFiles<halo_version>>();
        if(portal_generation != files.load_generation)
        {
            portal_generation = files.load_generation;
            portal_map        = files.container.internal_name() == "bloodgulch";
            portals_placed    = false;
        }
        if(portal_map && !portals_placed)
        {
            Veci2 const region = to_rs2_region(lumbridge);
            u64 const   body   = region_key(region.x, region.y);
            struct end_t
            {
                Vecf2               at;
                f32                 yaw;
                flag_t::flag_type_t type;
                u16                 channel;
                bool                away; /*!< In Gielinor */
            };
            std::array<end_t, 4> const ends = {{
                {gulch, gulch_yaw, flag_t::teleport_from, portal_there, false},
                {lumbridge, lumbridge_yaw, flag_t::teleport_to, portal_there, true},
                {lumbridge_path, lumbridge_path_yaw, flag_t::teleport_from, portal_back, true},
                {gulch + heading(gulch_yaw) * portal_gap, gulch_yaw, flag_t::teleport_to, portal_back, false},
            }};
            std::vector<flag_t> flags;
            for(auto const& end : ends)
            {
                auto const at = ground(end.at, end.away ? lumbridge_above : gulch_above, end.away ? body : 0);
                if(!at)
                    return;
                flag_t flag{};
                flag.pos        = *at;
                flag.yaw        = end.yaw;
                flag.type       = end.type;
                flag.team_index = end.channel;
                flags.push_back(flag);
            }
            files.netgame_flags.insert(files.netgame_flags.end(), flags.begin(), flags.end());
            files.flags_revision++;
            portals_placed = true;
            cDebug("RS2: portal at {} {} {}", flags[0].pos.x, flags[0].pos.y, flags[0].pos.z);
        }
        if(portals_revision != files.flags_revision)
        {
            portals_revision = files.flags_revision;
            build_portals(files.netgame_flags);
            place_planes(p, files);
        }
    }

    static Vecf2 heading(f32 yaw)
    {
        return {std::cos(yaw), std::sin(yaw)};
    }

    static bool is_portal(flag_t const& flag)
    {
        return flag.type == flag_t::teleport_from &&
               (flag.team_index == portal_there || flag.team_index == portal_back);
    }

    /* The model at each entrance, as regions are drawn. It is in metres,
     * Y up as Blender writes it, and opens toward its +X */
    void build_portals(std::vector<flag_t> const& flags)
    {
        std::vector<rs2::Vertex> vertices;
        std::vector<u16>         indices;
        /* It has no colours of its own; the shader is dim beside Halo's */
        struct part_t
        {
            semantic::Span<crunch::vertex const> vertices;
            semantic::Span<u16 const>            indices;
            std::array<u8, 3>                    color;
        };
        namespace mesh = blam::loading;
        std::array<part_t, 4> const parts = {{
            {mesh::cursed_portal_cube_vertices, mesh::cursed_portal_cube_indices, {128, 128, 128}},
            {mesh::cursed_portal_cylinder_vertices, mesh::cursed_portal_cylinder_indices, {225, 215, 195}},
            {mesh::cursed_portal_cylinder_001_vertices, mesh::cursed_portal_cylinder_001_indices, {225, 215, 195}},
            {mesh::cursed_portal_cube_001_vertices, mesh::cursed_portal_cube_001_indices, {200, 185, 160}},
        }};
        for(auto const& flag : flags)
        {
            if(!is_portal(flag))
                continue;
            Vecf2 const ahead = heading(flag.yaw), side{ahead.y, -ahead.x};
            for(auto const& part : parts)
            {
                u16 const first = static_cast<u16>(vertices.size());
                for(auto const& v : part.vertices)
                {
                    Vecf3 const at   = v.position / metres_per_unit;
                    Vecf2 const flat = ahead * at.x + side * at.z;
                    vertices.push_back({
                        .x = (flag.pos.x + flat.x) * world_scale,
                        .y = (flag.pos.y + flat.y) * world_scale,
                        .z = (flag.pos.z + at.y) * world_scale,
                        .r = part.color[0],
                        .g = part.color[1],
                        .b = part.color[2],
                    });
                }
                for(u16 i : part.indices)
                    indices.push_back(first + i);
            }
        }
        portal_draws.clear();
        if(indices.empty())
            return;
        auto const bytes_v = semantic::Span<rs2::Vertex const>(vertices.data(), vertices.size());
        auto const bytes_i = semantic::Span<u16 const>(indices.data(), indices.size());
        portal_vertices = api.alloc_buffer(gfx::buffers::vertex, semantic::RSCA::ReadOnly);
        portal_elements = api.alloc_buffer(gfx::buffers::element, semantic::RSCA::ReadOnly);
        portal_vertices->alloc();
        portal_elements->alloc();
        portal_vertices->commit(bytes_v.size_bytes());
        portal_elements->commit(bytes_i.size_bytes());
        portal_vertices->update(0, bytes_v);
        portal_elements->update(0, bytes_i);
        portal_vao->set_buffer(gfx::buffers::vertex, portal_vertices, 0);
        portal_vao->set_buffer(gfx::buffers::element, portal_elements);
        portal_draws.push_back({
            .elements =
                {
                    .count = static_cast<u32>(indices.size()),
                    .type  = semantic::type_t::u16,
                },
            .instances = {.count = 1},
        });
    }

    /* Halo's own teleporter plane in each portal: every peer has its own,
     * and moves it along when the portal is moved */
    void place_planes(Proxy& p, BlamFiles<halo_version> const& files)
    {
        blam::tag_index_view<halo_version> index(files.container);
        auto const tag = index.tag_of("scenery\\teleporter_shield\\teleporter");
        if(!tag.has_value())
            return;
        std::vector<Vecf3> at;
        for(auto const& flag : files.netgame_flags)
        {
            if(!is_portal(flag))
                continue;
            Quatf const turn = glm::angleAxis(flag.yaw, Vecf3{0.f, 0.f, 1.f});
            Vecf3 const spot = flag.pos + Vecf3{0.f, 0.f, plane_lift};
            at.push_back(spot);
            if(portal_planes_generation == files.load_generation && at.size() <= portal_planes.size())
            {
                for(auto ent : p.template select<Model>())
                    if(auto& model = ent.template get<Model>();
                       model.origin_object == *tag && model.position == portal_planes[at.size() - 1])
                    {
                        model.position  = spot;
                        model.rotation  = turn;
                        model.transform = glm::translate(Matf4(1), spot) * glm::mat4_cast(turn) *
                                          glm::scale(Matf4(1), Vecf3(model.scale));
                        break;
                    }
                continue;
            }
            GameEvent        ev{.type = GameEvent::SpawnObject};
            SpawnObjectEvent plane{
                .object     = (*tag)->as_ref(),
                .position   = spot,
                .rotation   = turn,
                .local_only = true,
                .scale      = plane_scale,
            };
            p.template subsystem<GameEventBus>().inject(ev, &plane);
        }
        portal_planes            = std::move(at);
        portal_planes_generation = files.load_generation;
    }

    /* The local views' regions, and the regions of everyone this peer
     * simulates: its seats and bots, and on a server the remote players */
    void update_centers(Proxy& p)
    {
        std::vector<Veci2> draw, physics;
        /* A client takes remote bodies from the server, and needs no ground under them */
        bool const client = p.template subsystem<NetworkState const>().remote_player_idx.has_value();
        auto const add = [](std::vector<Veci2>& to, Veci2 c) {
            if(std::ranges::find(to, c) == to.end())
                to.push_back(c);
        };
        for(auto e : p.select<PlayerCamera, PlayerInfo>())
        {
            auto const& [cam, info] = e.components();
            if(!info.spawned || seat_unused(info, cam))
                continue;
            Veci2 const region = to_rs2_region(cam.camera.position);
            if(info.is_local_seat() && cam.is_active())
            {
                add(draw, region);
                /* About to go through: what is there is ready by then */
                if(std::ranges::any_of(portal_planes, [&cam](Vecf3 const& at) {
                       return glm::distance(at, cam.camera.position) < portal_near;
                   }))
                    add(draw, to_rs2_region(lumbridge));
            }
            if(info.mode.physics || info.mode.simulated || (info.is_remote() && !client))
                add(physics, region);
        }
        /* Ground to arrive on has to be there before anyone does */
        if(portal_map)
            add(physics, to_rs2_region(lumbridge));
        auto const by_key = [](Veci2 c) { return region_key(c.x, c.y); };
        std::ranges::sort(draw, {}, by_key);
        std::ranges::sort(physics, {}, by_key);
        if(draw == draw_centers && physics == physics_centers)
            return;
        draw_centers    = std::move(draw);
        physics_centers = std::move(physics);
        request_wanted();
    }

    /* Drawn with the opaque world, so the sky, transparents and effects go over it */
    void draw(stage_t, view_t const& view) override
    {
        static std::vector<i32> const untextured{-1};
        draw_meshes(view, portal_vao, portal_draws, untextured);
        draw_meshes(view, region_vao, region_draws, region_draw_textures);
    }

    void draw_meshes(
        view_t const&                                 view,
        std::shared_ptr<gfx::vertex_array_t> const&   vao,
        std::vector<gfx::draw_command::data_t> const& draws,
        std::vector<i32> const&                       textures)
    {
        if(draws.empty())
            return;
        auto vert_u = gfx::make_uniform_list(
            typing::graphics::ShaderStage::Vertex,
            gfx::uniform_pair<Matf4 const>{
                {"camera"}, semantic::SpanOne<const Matf4>(view.camera)},
            gfx::uniform_pair<const f32>{
                {"world_scale"}, semantic::SpanOne(world_scale)});
        auto frag_u = gfx::make_uniform_list(
            typing::graphics::ShaderStage::Fragment,
            gfx::uniform_pair<const i32>{
                {"f_texture_ids"},
                semantic::Span<const i32>(
                    textures.data(),
                    std::min<size_t>(textures.size(), 256)),
            });
        auto frag_sampler = gfx::make_sampler_list(
            gfx::sampler_definition_t{
                typing::graphics::ShaderStage::Fragment,
                {"f_textures"},
                region_sampler,
            });

        gfx::view_state    state   = view.state;
        gfx::stencil_state stencil = view.stencil;
        auto               res     = api.submit(
            {
                .program  = region_program,
                .vertices = vao,
                .render_target = view.target,
                .call = {.indexed = true, .instanced = true},
                .data = draws,
            },
            vert_u,
            frag_u,
            frag_sampler,
            state,
            stencil,
            gfx::cull_state{
                .front_face = false,
            });
        if(res.has_value())
            cWarning("RS2: Failed to draw: {}", std::get<1>(*res));
    }

    gfx::api&                                api;
    PhysicsBus&                              physics;
    compo::EntityRef<compo::EntityContainer> world_entity;

    std::shared_ptr<gfx::vertex_array_t>   region_vao;
    std::vector<gfx::draw_command::data_t> region_draws;
    // parallel to region_draws: texture id per draw, -1 = flat colour
    std::vector<i32>                            region_draw_textures;
    std::shared_ptr<gfx::buffer_t>              vertex_buf;
    std::shared_ptr<gfx::buffer_t>              element_buf;
    std::shared_ptr<gfx::compat::texture_2da_t> region_tex;
    std::shared_ptr<gfx::sampler_t>             region_sampler;
    std::shared_ptr<gfx::program_t>             region_program;

    static constexpr u32 vertex_capacity =
        64 * 1024 * 1024 / sizeof(rs2::Vertex);
    static constexpr u32 element_capacity = 32 * 1024 * 1024 / sizeof(u16);

    // `loader` is only touched from the worker queue after construction
    rs::AnyLoader                                    loader;
    rq::runtime_queue*                               worker{};
    std::function<void(std::shared_ptr<RegionData>)> on_built;
#if defined(FEATURE_ENABLE_BULLET3)
    std::function<void(std::shared_ptr<PhysicsRegion>)> on_physics_built;
    // region keys with a live physics body (entity_id = region_key)
    std::set<u64> physics_bodies;

    // map links (built once on the worker) + their live sensor boxes.
    // Link body entity ids = link_body_bit | index into `links`; region
    // keys never reach that bit (region_key tops out around bit 38).
    static constexpr u64 link_body_bit = 1ull << 62;
    std::function<void(std::shared_ptr<std::vector<rs2::MapLink>>)> on_links;
    std::vector<rs2::MapLink>                                       links;
    std::set<u64>                                                   link_bodies;
    u64 last_overlap_link{0};
#endif

    RangeAllocator vertex_alloc{vertex_capacity};
    RangeAllocator element_alloc{element_capacity};

    std::shared_ptr<gfx::vertex_array_t>   portal_vao;
    std::shared_ptr<gfx::buffer_t>         portal_vertices;
    std::shared_ptr<gfx::buffer_t>         portal_elements;
    std::vector<gfx::draw_command::data_t> portal_draws;
    std::vector<Vecf3>                     portal_planes; /*!< Where each was last put */
    u32                                    portal_planes_generation{0};
    u32                                    portal_generation{0};
    u32                                    portals_revision{0};
    bool                                   portal_map{false};
    bool                                   portals_placed{false};

    static constexpr f32 portal_near = 15.f; /* wu */
    static constexpr f32 metres_per_unit = 3.048f;
    /* As high as the portal's opening; its sides end inside the pillars */
    static constexpr f32 plane_scale = 2.2f;
    static constexpr f32 plane_lift  = .1f; /* wu */
    /* Teleporter channels no map uses */
    static constexpr u16 portal_there = 96;
    static constexpr u16 portal_back  = 97;
    static constexpr f32 portal_gap   = 3.f; /* wu from the portal one comes back beside it */
    /* The middle of the valley, as far from either base */
    const Vecf2 gulch{56.5f, -127.f};
    static constexpr f32   gulch_yaw   = .6f;
    static constexpr f32   gulch_above = 20.f; /* wu, over any ground there */
    const Vecf2 lumbridge{2060.f, 2060.f};
    static constexpr f32   lumbridge_yaw   = 0.f;
    static constexpr f32   lumbridge_above = 5.f;
    /* On the path between the fountains, beside where one arrives */
    const Vecf2          lumbridge_path{2062.2f, 2063.f};
    static constexpr f32 lumbridge_path_yaw = -1.5708f;

    std::map<u64, ResidentRegion> resident;
    std::set<u64>                 pending;
    std::vector<Veci2>            draw_centers, physics_centers;

    const f32 world_scale{200.f};

    // sentinel: first frame always triggers a request
    Veci2 last_region{INT32_MIN, INT32_MIN};
};

void setup_cursed_loaders(compo::EntityContainer& e)
{
    if(auto cache = platform::env::var("RS2_CACHE"))
    {
        auto&               physics_bus = e.subsystem_cast<PhysicsBus>();
        compo::EntityRecipe recipe      = {
                 .components =
                {
                    compo::type_hash_v<PhysicsData>(),
                    compo::type_hash_v<DebugDraw>(),
                },
        };
        auto world_entity = e.create_entity(recipe);
        auto& loader = e.register_subsystem_inplace<RS2CacheLoader>(
            std::ref(e.subsystem_cast<gfx::system>()),
            std::ref(physics_bus),
            world_entity,
            cache.value());
        e.subsystem_cast<RenderHooks>().add(RenderHook::AfterOpaque, &loader);
    }
}

} // namespace cursed
