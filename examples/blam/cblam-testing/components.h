#pragma once

#include "access.h"
#include "allocators.h"
#include "caching/caching.h"
#include "game_events.h"
#include "types.h"

#include <blam/volta/blam_antr.h>
#include <blam/volta/blam_collision.h>
#include <blam/volta/blam_scenario.h>
#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <coffee/core/input/standard_input_handlers.h>
#include <peripherals/concepts/graphics_api.h>
#include <utility>

using ERef = compo::EntityRef<compo::EntityContainer>;

using comp_app::detail::duration;
using comp_app::detail::time_point;

using vertex_type      = blam::vert::vertex<blam::vert::uncompressed>;
using xbox_vertex_type = blam::vert::vertex<blam::vert::compressed>;

using light_vertex_type = blam::vert::light_vertex<blam::vert::uncompressed>;
using light_xbox_vertex_type = blam::vert::light_vertex<blam::vert::compressed>;

using compo::ComponentRef;
using compo::EntityContainer;

enum Passes
{
    // Skybox passes — drawn before everything, no depth write
    Pass_SkyOpaque,
    Pass_SkyAdditive,
    Pass_SkyMultiply,
    Pass_SkyGlass,
    Pass_LastSky = Pass_SkyGlass,

    // Opaque world geometry — depth write on, stencil write
    Pass_Opaque,
    Pass_Alphatest,
    Pass_LastOpaque = Pass_Alphatest,

    // Transparent world geometry — depth write off
    Pass_Additive,
    Pass_Multiply,
    Pass_Water,
    Pass_Glass,
    Pass_Max, // component_max blend (GL_MAX), e.g. stacked holograms

    // Effects that rely on framebuffer data, read from a copy of the world
    // taken before first-person is drawn
    Pass_Postprocess,

    // First-person models — drawn after the world into a depth slice nearest
    // the camera, only for the owning seat. Models only, so no water
    Pass_FP_Opaque,
    Pass_FP_Additive,
    Pass_FP_Multiply,
    Pass_FP_Max,
    Pass_FP_Glass,
    Pass_LastFP = Pass_FP_Glass,
    Pass_FP_Postprocess, // reads the same pre-first-person copy

    Pass_Count,
};

inline bool pass_is_first_person(Passes pass)
{
    return pass >= Pass_FP_Opaque && pass <= Pass_FP_Postprocess;
}

inline bool pass_is_postprocess(Passes pass)
{
    return pass == Pass_Postprocess || pass == Pass_FP_Postprocess;
}

/* Blended passes, sorted by depth and inserted one instance per draw */
inline bool pass_is_sorted(Passes pass)
{
    return pass > Pass_LastOpaque && pass != Pass_FP_Opaque;
}

/* Which set of passes a shader is placed in */
enum class render_layer
{
    world,
    skybox,
    first_person,
};

struct Visibility
{
    using value_type = Visibility;
    using type       = compo::alloc::BufferedContainer<value_type, 2>;

    // Viewport ID: player ID/mirror
    // Only player 1 and 2 have a mirror as per the old campaign limitations
    using viewport_id = std::pair<u32, bool>;

    /* A value for some of the viewports, of four seats and their mirrors */
    template<typename T>
    struct per_viewport
    {
        T const* find(viewport_id const& id) const
        {
            u32 const at = place(id);
            return at < values.size() && known >> at & 1 ? &values[at] : nullptr;
        }
        T& operator[](viewport_id const& id)
        {
            u32 const at = place(id);
            if(at >= values.size())
                Throw(std::out_of_range("no such viewport"));
            known |= 1 << at;
            return values[at];
        }
        bool any(auto&& pred) const
        {
            for(u32 i = 0; i < values.size(); i++)
                if(known >> i & 1 && pred(values[i]))
                    return true;
            return false;
        }

        std::array<T, 8> values{};
        u8               known{0}; /*!< Bit per value */

      private:
        static u32 place(viewport_id const& id)
        {
            return id.first * 2 + id.second;
        }
    };

    per_viewport<bool> visible{};
    // Detail level the occluder picked, per viewport, in mod2_lod order
    per_viewport<u8> lod{};
    // Interior is invariant to viewports
    bool interior{false};

    u8 lod_for(u32 player_id = 0, bool mirror = false) const
    {
        u8 const* picked = lod.find({player_id, mirror});
        return picked ? *picked : 0;
    }
    // Set for player biped to prevent rendering for self
    std::optional<u32> skip_render_for;
    // Set for first-person models, only drawn for their owner and never culled
    std::optional<u32> only_render_for;
    bool _dummy{};

    /* `show_self`: draw own biped, for third-person cameras */
    bool visible_for(
        u32 player_id = 0, bool mirror = false, bool show_self = false) const
    {
        if(only_render_for.has_value())
            return !mirror && *only_render_for == player_id;
        if(skip_render_for.has_value() && !mirror && !show_self)
            if(*skip_render_for == player_id)
                return false;
        bool const* seen = visible.find({player_id, mirror});
        return !seen || *seen;
    }

    bool visible_any() const
    {
        return !visible.known || visible.any(std::identity{});
    }

    void hide_all()
    {
        visible.values.fill(false);
    }

    void set_visibility(bool visible, u32 player_id = 0, bool mirror = false)
    {
        if(skip_render_for.has_value())
            if(*skip_render_for == player_id)
                return;
        this->visible[std::make_pair(player_id, mirror)] = visible;
    }

    bool& visibility(u32 player_id = 0, bool mirror = false)
    {
        if(skip_render_for.has_value())
            if(*skip_render_for == player_id)
                return _dummy;
        return visible[std::make_pair(player_id, mirror)];
    }

    // TODO: We need to decide at some point if visibility extends from server
    // to client data
};

/*! Per-frame draw bookkeeping, kept apart from the geometry it draws */
struct DrawState
{
    using value_type = DrawState;
    using type       = compo::alloc::VectorContainer<value_type>;

    Passes            current_pass{Pass_Opaque};
    gfx::draw_command draw;
};

struct BspReference
{
    using value_type = BspReference;
    using type       = compo::alloc::VectorContainer<value_type>;

    generation_idx_t bsp;
    generation_idx_t shader;
    generation_idx_t lightmap;

    Vecf3 sort_center{};

    u32 cluster_idx{std::numeric_limits<u32>::max()};
    u32 subcluster_idx{std::numeric_limits<u32>::max()};
    /* All clusters owning this chunk's faces (boundary-straddling chunks have
     * several); the occluder hides the chunk when none is PVS-visible.
     * Empty = no cluster info, never PVS-culled. */
    std::vector<u16> clusters{};
    /* Chunk AABB (BSP space) for frustum culling; valid when has_bounds. */
    Vecf3 bmin{};
    Vecf3 bmax{};
    bool  has_bounds{false};
};

struct model_tracker_t
{
    u16  bucket;
    u16  draw;
    u16  instance;
    bool enabled{false};
    u32  epoch{0};
};

static_assert(sizeof(model_tracker_t) == 12);

struct MeshTrackingData
{
    using value_type = MeshTrackingData;
    using type       = compo::alloc::VectorContainer<value_type>;

    model_tracker_t model_id;
};

struct SubModel
{
    using value_type = SubModel;
    using type       = compo::alloc::VectorContainer<value_type>;

    u64 parent;
    u16 cluster;

    generation_idx_t shader;
    generation_idx_t model;
    /* Detail levels this part is drawn for, bit per mod2_lod */
    u8 lod_mask{0x1F};
    /* An overlay drawn only while this object function output is on */
    libc_types::i8 gate{-1};

    template<typename ModelT>
    bool shown(ModelT const& model) const
    {
        return gate < 0 || model.object_function[gate] > .01f;
    }

    template<typename V>
    void initialize(
        generation_idx_t                       model_idx,
        typename ModelItem<V>::SubModel const& model_,
        DrawState&                             state)
    {
        state.draw.call = {
            .indexed   = true,
            .instanced = true,
            .mode      = gfx::drawing::primitive::triangle_strip,
        };
        state.draw.data = {
            model_.draw,
        };
        model  = model_idx;
        shader = model_.shader;
    }
};

template<typename SpawnType>
requires(!std::is_same_v<SpawnType, blam::scn::multiplayer_equipment>)
//
static Quatf spawn_rotation_to_quat(SpawnType const* spawn)
{
    return Quatf(Vecf3(0, 0, 1) * spawn->rot.x) *
           Quatf(Vecf3(0, 1, 0) * spawn->rot.y) *
           Quatf(Vecf3(1, 0, 0) * spawn->rot.z);
}

template<typename SpawnType>
requires std::is_same_v<SpawnType, blam::scn::multiplayer_equipment>
//
static Quatf spawn_rotation_to_quat(SpawnType const* spawn)
{
    return Quatf(Vecf3(0, 0, spawn->facing));
}

/*! A colour as an object carries it: rgb8 with bit 24 set, so 0 is none */
inline libc_types::u32 pack_color(Vecf3 const& c)
{
    auto const byte = [](libc_types::f32 v) {
        return static_cast<libc_types::u32>(glm::clamp(v, 0.f, 1.f) * 255.f + .5f);
    };
    return 0x01000000u | byte(c.x) | (byte(c.y) << 8) | (byte(c.z) << 16);
}

struct Model
{
    using value_type = Model;
    using type       = compo::alloc::VectorContainer<value_type>;
    using tag_type   = value_type;

    Matf4 transform; /*!< As drawn, between the last two ticks if it moves */
    Vecf3 position;
    Quatf rotation;
    f32   scale{1.f}; /*!< A script's, applied after rotation */

    /*! The pose a tick ago, for drawing between ticks */
    Vecf3 tick_position{};
    Quatf tick_rotation{1.f, 0.f, 0.f, 0.f};
    bool  tick_posed{false};

    generation_idx_t                              model;
    std::vector<ERef>                             parts;
    semantic::mem_chunk<blam::mod2::region const> regions;

    blam::tag_t const* tag{nullptr};
    blam::tag_t const* origin_object{nullptr};
    /*! The unit whose change colours it wears, without an origin object (players) */
    blam::tag_t const* colors_of{nullptr};
    /*! A weapon on the ground: the battery it was dropped with */
    libc_types::f32 item_age{0.f};
    /*! And the rounds left in it; see SpawnObjectEvent::rounds */
    std::optional<std::array<libc_types::u16, 2>> item_rounds;
    /*! Dropped by a unit; see SpawnObjectEvent::litter */
    bool litter{false};
    /*! A breakable object's body left; a vehicle at 0 is a wreck */
    libc_types::f32 body{1.f};

    /*! Active camouflage: drawn as a refraction of what is behind it */
    bool camouflaged{false};
    /* Region permutations, as mod2::header::model_at takes them */
    libc_types::u32 permutations{0};

    std::array<generation_idx_t, 5> lod_models{};
    std::array<libc_types::f32, 5>  lod_cutoff{};
    u8                              lod_built{0};
    libc_types::f32 render_radius{0.f};

    u8 lod_resolve(u8 wanted) const
    {
        for(int l = std::min<int>(wanted, 4); l >= 0; l--)
            if((lod_built >> l) & 1)
                return static_cast<u8>(l);
        for(int l = wanted + 1; l < 5; l++)
            if((lod_built >> l) & 1)
                return static_cast<u8>(l);
        return 0;
    }

    bool has_lods() const
    {
        for(auto cutoff : lod_cutoff)
            if(cutoff > 0.f)
                return true;
        return false;
    }

    std::array<libc_types::f32, 4> object_function{{-1.f, -1.f, -1.f, -1.f}};
    libc_types::f32                meter_value{-1.f};
    /*! Its own change colours A..D, packed as pack_color(); 0 = the tag's */
    std::array<libc_types::u32, 4> change_colors{};

    template<typename T>
    void initialize(T const* spawn)
    {
        position = spawn->pos;
        rotation = spawn_rotation_to_quat(spawn);
        update_matrix();
    }

    void update_matrix()
    {
        transform = placed();
    }

    /*! Where it stands on the tick; `transform` is how it is drawn, which
     *  between ticks runs on past it */
    Matf4 placed() const
    {
        return glm::translate(Matf4(1), position) * glm::mat4_cast(rotation) * glm::scale(Matf4(1), Vecf3(scale));
    }
};

struct ObjectSpawn
{
    using value_type = ObjectSpawn;
    using type       = compo::alloc::VectorContainer<value_type>;

    blam::scn::object_spawn const* header = nullptr;
    blam::tag_t const*             tag    = nullptr;
    libc_types::f32                power{-1.f};
};

/*! A machine or control: how far along its position animation it is and
 *  how powered, and where it is going. Positions and powers in device
 *  groups follow their group's value */
struct DeviceState
{
    using value_type = DeviceState;
    using type       = compo::alloc::VectorContainer<value_type>;

    blam::scn::device const*         tag{nullptr};
    blam::scn::machine const*        machine{nullptr}; /*!< Machines only */
    blam::scn::device_control const* control{nullptr}; /*!< Controls only */
    i16 power_group{-1};
    i16 position_group{-1};
    u16 flags{0};      /*!< Scenario device flags */
    u16 kind_flags{0}; /*!< Scenario machine or control flags */

    f32 power{1.f};
    f32 power_target{1.f};
    f32 position{0.f};
    f32 position_target{0.f};
    f32 open_left{0.f};  /*!< Doors: seconds held open after a unit leaves */
    /*! Group values last taken: a group moves its devices when it changes,
     *  so a door can open on its own without moving the rest */
    f32 position_seen{-1.f};
    f32 power_seen{-1.f};
    u32 snaps{0}; /*!< Times set without moving there, for replicas */
    bool used{false};    /*!< Changes once, and has */
    bool automatic{true}; /*!< Doors: open for units nearby */

    /* Scenario device flags */
    static constexpr u16 initially_open  = 0x1;
    static constexpr u16 initially_off   = 0x2;
    static constexpr u16 changes_once    = 0x4;
    static constexpr u16 reversed        = 0x8;
    static constexpr u16 not_usable      = 0x10;
    /* Scenario machine flags */
    static constexpr u16 not_automatic = 0x1;
    static constexpr u16 one_sided     = 0x2;
    /* Scenario control flags */
    static constexpr u16 both_sides = 0x1;
};

struct MultiplayerSpawn
{
    using value_type = MultiplayerSpawn;
    using type       = compo::alloc::VectorContainer<value_type>;

    blam::scn::multiplayer_equipment const* spawn      = nullptr;
    blam::scn::item_collection const*       collection = nullptr;
    blam::scn::item const*                  item       = nullptr;
};

template<blam::tag_class_t TC, typename DataType, typename SourceType>
struct ShaderTemplate
{
    static constexpr blam::tag_class_t tag_class = TC;

    using data_type   = DataType;
    using source_type = SourceType;
};

struct ShaderData
{
    using value_type = ShaderData;
    using type       = compo::alloc::VectorContainer<value_type>;

    blam::tag_t const*                        shader_tag;
    blam::shader::radiosity_properties const* shader;

    bool camouflaged{false};

    generation_idx_t shader_id;

    template<typename T>
    inline T const* shader_data() const
    {
        return C_RCAST<T const*>(shader);
    }

    template<typename V>
    inline Passes get_render_pass(
        ShaderCache<V>& cache, render_layer layer = render_layer::world) const
    {
        using tc = blam::tag_class_t;
        using namespace enum_helpers;
        using namespace blam::shader;

        [[maybe_unused]] auto name =
            shader_tag->to_name().to_string(cache.magic);

        auto sky_pass = [layer](Passes p) -> Passes {
            switch(layer)
            {
            case render_layer::world:
                return p;
            case render_layer::skybox:
                switch(p)
                {
                case Pass_Opaque:
                case Pass_Alphatest:
                    return Pass_SkyOpaque;
                case Pass_Additive:
                    return Pass_SkyAdditive;
                case Pass_Multiply:
                    return Pass_SkyMultiply;
                default:
                    return Pass_SkyGlass;
                }
            case render_layer::first_person:
                switch(p)
                {
                case Pass_Opaque:
                case Pass_Alphatest:
                    return Pass_FP_Opaque;
                case Pass_Additive:
                    return Pass_FP_Additive;
                case Pass_Multiply:
                    return Pass_FP_Multiply;
                case Pass_Max:
                    return Pass_FP_Max;
                default:
                    return Pass_FP_Glass;
                }
            }
            return p;
        };

        switch(shader_tag->tagclass_e[0])
        {
        case tc::soso: {
            auto info = shader_data<shader_model>();
            // TODO: Distinguish other postprocess shaders
            if(camouflaged)
                return layer == render_layer::first_person
                           ? Pass_FP_Postprocess
                           : Pass_Postprocess;
            bool alpha_test =
                !feval(info->flags & shader_model::model_flags::no_alpha_test);
            return sky_pass(alpha_test ? Pass_Alphatest : Pass_Opaque);
        }
        case tc::schi: {
            shader_chicago<blam::pc_version_t> const* info =
                shader_data<shader_chicago<blam::pc_version_t>>();
            using fb = chicago::framebuffer_blending;
            switch(info->transparent.blend_function)
            {
            case fb::multiply:
            case fb::double_multiply:
                return sky_pass(Pass_Multiply);
            case fb::add:
            case fb::alpha_multiply_add:
                return sky_pass(Pass_Additive);
            default:
                return sky_pass(Pass_Glass);
            }
        }
        case tc::scex: {
            shader_chicago_extended<blam::pc_version_t> const* info =
                shader_data<shader_chicago_extended<blam::pc_version_t>>();
            using fb = chicago::framebuffer_blending;
            switch(info->transparent.blend_function)
            {
            case fb::multiply:
            case fb::double_multiply:
                return sky_pass(Pass_Multiply);
            case fb::add:
            case fb::alpha_multiply_add:
                return sky_pass(Pass_Additive);
            default:
                return sky_pass(Pass_Glass);
            }
        }
        case tc::sotr: {
            shader_transparent const* info = shader_data<shader_transparent>();
            using fb                       = chicago::framebuffer_blending;
            switch(info->transparent.blend_function)
            {
            case fb::multiply:
            case fb::double_multiply:
                return sky_pass(Pass_Multiply);
            case fb::add:
            case fb::alpha_multiply_add:
            case fb::component_min:
                /* min has no dedicated state; additive is the closest match. */
                return sky_pass(Pass_Additive);
            case fb::component_max:
                /* true GL_MAX so stacked hologram layers stay bounded
                 * (additive would sum overlaps to white). */
                return sky_pass(Pass_Max);
            default:
                return sky_pass(Pass_Glass);
            }
        }
        case tc::swat:
            return sky_pass(Pass_Water);
        case tc::sgla:
            return sky_pass(Pass_Glass);
        case tc::senv: {
            shader_env const* info = shader_data<shader_env>();
            Passes p = feval(info->flags & shader_env::flags_t::alpha_tested)
                           ? Pass_Alphatest
                           : Pass_Opaque;
            return sky_pass(p);
        }
        case tc::smet:
            return sky_pass(Pass_Glass);
        case tc::spla:
            /* Plasma is glowing energy — rendered additively. */
            return sky_pass(Pass_Additive);
        default:
            return sky_pass(Pass_Opaque);
        }
    }

    template<typename V>
    inline ShaderItem const& get_shader(ShaderCache<V>& cache) const
    {
        return cache.find(shader_id)->second;
    }

    template<typename T>
    inline bool match_data() const
    {
        return T::tag_class == shader_tag->tagclass_e[0];
    }

    void initialize(ShaderItem const& shader_, SubModel const& submod)
    {
        shader     = shader_.header;
        shader_tag = shader_.tag;
        shader_id  = submod.shader;
    }
};

struct DebugDraw
{
    using value_type = DebugDraw;
    using type       = compo::alloc::VectorContainer<value_type>;

    gfx::draw_command::data_t data{};
    u32                       color_ptr;
    bool                      selected{false};
};

struct TriggerVolume
{
    using value_type = TriggerVolume;
    using type       = compo::alloc::VectorContainer<value_type>;

    blam::scn::trigger_volume const* trigger_volume{nullptr};
};

struct Light
{
    using value_type = Light;
    using type       = compo::alloc::VectorContainer<value_type>;

    blam::scn::skybox::light const* light{nullptr};
    blam::mod2::marker const*       positioning{nullptr};

    Matf4 transform;
};

/**
 * Cluster association info
 * Attaches an object to a cluster, for occlusion purposes
 */
struct Cluster
{
    using value_type = Cluster;
    using type       = compo::alloc::VectorContainer<value_type>;

    blam::bsp::cluster const* cluster;
    u32                       id;

    bool contains(Matf4 const& transform, blam::bsp_ptr const& magic) const
    {
        auto subclusters_ = cluster->sub_clusters.data(magic);
        if(!subclusters_.has_value())
            return false;
        Span<blam::bsp::subcluster const> subclusters = subclusters_.value();
        Vecf3 probe = transform * Vecf4(Vecf3(0), 1);
        for(blam::bsp::subcluster const& cluster : subclusters)
        {
            if(!cluster.bounds.contains(probe))
                continue;
            return true;
        }
        return false;
    }
};

struct WorldInfo
{
    using value_type = WorldInfo;
    using type       = compo::alloc::VectorContainer<value_type>;

    blam::scn::skybox const* skybox{nullptr};
};

/**
 * Depth info for sorting objects in space relative to the camera
 * Contains
 * 1) a position in world-space and
 * 2) the relative distance to the camera (updated per-frame)
 * This can help drawing opaque objects more efficiently
 * based on the depth buffer
 */
struct DepthInfo
{
    using value_type = DepthInfo;
    using type       = compo::alloc::VectorContainer<value_type>;

    Vecf3 position;
    Vecf3 distance;

    bool masked{
        false}; /*! Objects such as transparent ones need to be drawn anyway */
};

/*! A coll tag in object space (bind pose) */
struct CollisionGeometry
{
    /*! One convex hull per collision node */
    struct node_t
    {
        std::vector<Vecf3> points;
        /*! Its surfaces, 3 of its points per triangle, kept only where it isn't convex
         * (an elevator car), as a hull would fill it in */
        std::vector<libc_types::u16> concave;
        /*! The same surfaces as convex polygons, where it isn't convex: a
         *  moving body gets a thin slab per polygon, keeping it hollow */
        std::vector<std::vector<Vecf3>> polygons;
        i32                bone{-1};
        i16                node{-1}; /*!< Its coll tag node; nodes without a shape have no hull */
        bool               head{false};
        i16                material{-1}; /*!< Into the coll tag's materials */
        /*! Its material's kind, what projectiles respond to; none if unset */
        libc_types::u16 material_type{0xFFFF};
    };

    std::vector<node_t> nodes;
    /*! Exact surfaces, 3 per triangle, of the nodes' points counted through */
    std::vector<libc_types::u16> triangles;
    /*! Each triangle's material kind, as node_t::material_type */
    std::vector<libc_types::u16> triangle_materials;
};

/*! A phys tag: the body's mass and the spheres (mass points) it meets the
 * world with, model space */
struct MassPoints
{
    struct powered_t
    {
        bool traction{false}; /*!< ground friction: drives the vehicle */
        bool antigrav{false};
        f32  strength{0.f};
        f32  offset{0.f};
        f32  height{0.f};
        f32  damp_fraction{0.f};
        f32  normal_k1{1.f};
        f32  normal_k0{0.f};
    };

    struct point_t
    {
        enum class friction_t : u16
        {
            point,
            forward,
            left,
            up,
        };

        Vecf3      position{};
        Vecf3      forward{1, 0, 0};
        Vecf3      up{0, 0, 1};
        f32        radius{0.f};
        f32        mass{0.f};
        i16        powered{-1};
        friction_t friction{friction_t::point};
        f32        parallel{1.f};
        f32        perpendicular{1.f};
    };

    f32   mass{0.f};
    f32   radius{0.f}; /*!< How far its torques reach */
    Vecf3 center_of_mass{};
    Vecf3 moments{}; /*!< Principal inertia, xx yy zz */
    f32   gravity_scale{1.f};
    f32   ground_friction{0.f};
    f32   ground_depth{0.f};
    f32   ground_damp_fraction{0.f};
    f32   ground_normal_k1{1.f};
    f32   ground_normal_k0{0.f};
    f32   air_friction{0.f};

    std::vector<powered_t> powered;
    std::vector<point_t>   points;
};

/*! How a vehicle tag drives, per second and in radians */
struct VehicleDrive
{
    enum type_t : u16
    {
        human_tank,
        human_jeep,
        human_boat,
        human_plane,
        alien_scout,
        alien_fighter,
        turret,
    };

    type_t type{human_jeep};
    f32    forward_speed{0.f};
    f32    reverse_speed{0.f};
    f32    acceleration{0.f};
    f32    deceleration{0.f};
    f32    max_turn{0.f};  /*!< Steered wheel angle */
    f32    turn_rate{0.f}; /*!< How fast the wheels or the body turn */
    f32    wheel_circumference{0.f};
    f32    blur_speed{0.f}; /*!< Past it the wheels show their ~blur permutation */
    f32    slide_speed{0.f}; /*!< Sideways, either way */
    f32    slide_acceleration{0.f};
    /*! Seconds the driver's seat takes to power the engine up and down */
    f32 powerup{0.f};
    f32 powerdown{0.f};

    /*! Braking; tags without one slow down as fast as they speed up */
    f32 deceleration_or_accel() const
    {
        return deceleration > 0.f ? deceleration : acceleration;
    }
};

/*! A projectile in flight, moved by ProjectileSystem */
struct Projectile
{
    using value_type = Projectile;
    using type       = compo::alloc::VectorContainer<value_type>;

    blam::scn::projectile const* tag{nullptr};
    Vecf3                        velocity{}; /* wu/s */
    libc_types::f32              travelled{0.f};
    libc_types::f32              age{0.f};
    libc_types::f32              timer{-1.f}; /* seconds to detonation, <0 = not started */
    libc_types::u64              owner{0};    /* passes through its body */
    libc_types::u64              shooter{0};  /* credited with its hits */
    libc_types::f32              power{1.f};  /* how much of its damage it does */
    libc_types::u64              target{0};   /* the unit a guided one seeks */
    libc_types::u32              bounces{0};
    bool                         attached{false}; /* stuck where it hit */
    libc_types::u64              attached_to{0};  /* the unit it stuck to, if one */
    Vecf3                        attach_offset{}; /* in that unit's model space */
    bool                         resting{false};  /* settled where it fell */
    bool                         flew_by{false};  /* past a local ear, heard */
    bool                         combined{false}; /* gone into a super detonation */
    bool                         gate{false};     /* out of a gravity rifle's gate */
    /* Where it was fired and where it ended: a shot spent in its first tick
     * stays one frame more for its contrail to span the two */
    Vecf3 origin{};
    Vecf3 end{};
    bool  spent{false};

    /*! Bullets fast enough to resolve as the trigger is pulled, along a
     *  ray of `reach` */
    static constexpr libc_types::f32 hitscan_speed = 8.f;   /* wu per tick */
    static constexpr libc_types::f32 hitscan_reach = 300.f; /* without a range */

    static bool hitscan(blam::scn::projectile const& tag)
    {
        return tag.initial_velocity >= hitscan_speed;
    }

    static libc_types::f32 reach(blam::scn::projectile const& tag)
    {
        return tag.maximum_range > 0.f ? tag.maximum_range : hitscan_reach;
    }
};

/*! Collision for a world object: static ones use the exact coll surfaces,
 * moving ones its hulls, or a box/sphere when there is no coll tag */
/* Stands tip-up, and calls a storm down where it spawns */
inline constexpr std::string_view gravity_rifle_tag =
    "weapons\\gravity rifle\\gravity rifle";

struct ObjectPhysics
{
    using value_type = ObjectPhysics;
    using type       = compo::alloc::VectorContainer<value_type>;

    std::shared_ptr<CollisionGeometry const> collision;
    /*! Vehicles: the body and what it touches the ground with */
    std::shared_ptr<MassPoints const> mass_points;
    std::optional<VehicleDrive>       drive;

    Vecf3 half_extents{}; /*!< Box, when there is no collision */
    Vecf3 center{};       /*!< Box/sphere centre in object space */
    Vecf3 center_of_mass{}; /*!< Hulls without a phys tag turn about this */
    f32   radius{0.f};    /*!< Sphere instead of a box */
    f32   mass{0.f};      /*!< 0 = static */
    bool  item{false};    /*!< Only collides with the world and other items */
    bool  upright{false}; /*!< Bipeds: never tip, hulls follow the pose */
    bool  flying{false};  /*!< Bipeds that fly (sentinels, monitors): no gravity, they hold their height */
    bool  passes_bipeds{false}; /*!< Bipeds that go through others (infection forms) */
    /*! Items: Hz of a spring turning the model's +X (its tip) up, 0 = none */
    f32   tip_up{0.f};
    bool  player_enterable{true}; /*!< unit_set_enterable_by_player */
    bool  collideable{true};      /*!< object_set_collideable: false passes through all */
    /*! The physics material; < 0 keeps the default */
    f32   friction{-1.f};
    f32   restitution{-1.f};
    bool  animated{false}; /*!< Devices: still, but hulls follow the pose */
    f32   max_slope{0.f};  /*!< Bipeds: steepest ground walked up, radians; 0 = any */
    f32   pill_radius{0.f}; /*!< Bipeds: of the pill their tag moves them by; 0 = none */
    f32   pill_centre{0.f}; /*!< Above the biped's origin */

    /*! Who moves a body with mass: this peer's simulation, or someone else
     * (the server) through Model, with the body following kinematically */
    enum authority_t : u8
    {
        Simulated,
        Follower,
    } authority{Simulated};

    /*! Simulated bodies, as of the last physics step */
    Vecf3 linear_velocity{};
    Vecf3 angular_velocity{};
    bool  sleeping{false};
    bool  grounded{false}; /*!< Upright bodies: world geometry just under it */
    Vecf3 walking{};       /*!< Upright bodies: its own stride, pushes left out */
    bool  teleported{false}; /*!< Moved by hand: the body starts over there */
    bool  scripted{false};   /*!< Moved by a script: carried, not simulated */
    bool  seated{false};     /*!< A script's rider: inside its vehicle, touching nothing */
    libc_types::u64 seated_in{0}; /*!< A script's rider: the vehicle */
    libc_types::i16 seat{-1};     /*!< A script's rider: the vehicle's seat */
    bool  yields{false};     /*!< A rider: gets out for a player who asks, as the server has it */
    bool  recorded{false};   /*!< Driven by a script's recording: runs nobody down */

    /*! Vehicles, as of the last physics step */
    struct vehicle_t
    {
        std::vector<f32> ground_depth; /*!< Per mass point, 0 = off it */
        /*! Wheel centres above the ground along the suspension, negative
         *  when it is out of reach */
        std::vector<f32> ground_height;
        f32              steering{0.f}; /*!< Steered wheels, radians */
        f32              throttle{0.f}; /*!< The driver's, -1..1 */
        f32              slip{0.f};     /*!< Fastest sideways tire slide */
    } vehicle;
};

struct PhysicsData
{
    using value_type = PhysicsData;
    using type       = compo::alloc::VectorContainer<PhysicsData>;

    u64   physics_id{0};
    Vecf3 velocity;
    Vecf3 acceleration;
    Vecf3 position; /*!< Body origin */

    bool enabled{false};
    bool kinematic{false};
    bool grounded{false};
    Vecf3 walking{}; /*!< Its own stride, pushes left out */
    Vecf3 moving{};  /*!< The body's velocity, as of the last physics step */
    u64   deck{0};   /*!< The vehicle it stands on, 0 on the ground */

    u64 grabbed{0}; /*!< Entity this player carries (forge), 0 = none */

    /*! Initial velocity of the next body, e.g. exiting a vehicle; used once */
    std::optional<Vecf3> launch;
};

struct NetworkInfo
{
    using value_type = NetworkInfo;
    using type       = compo::alloc::VectorContainer<value_type>;

    blam::tagref_t object;
    u32            instance_id{0};
    bool           connected{};

    struct
    {
        bool transform : 1 {false};
        bool viewport : 1 {false};
        bool permissions : 1 {false};
    } changes;
    bool sent_physics{false};
    bool sent_light{false}; /*!< The flashlight as last sent */
    bool sent_crouched{false};

    /*! How much this object matters to each player who sees it, from
     *  NetworkRelevance on the server; Networking sends it to each by this */
    struct relevance_t
    {
        u32 viewer{0};      /*!< The viewing player's index */
        f32 relevance{0.f}; /*!< 0 out of sight and far, 1 close or in view */
        f32 priority{0.f};  /*!< Relevance weighed by what it is */
        std::chrono::milliseconds update_period{1000};
    };
    std::vector<relevance_t> relevance;

    relevance_t const* relevance_for(u32 viewer) const
    {
        for(auto const& r : relevance)
            if(r.viewer == viewer)
                return &r;
        return nullptr;
    }
};

struct PlayerInfo
{
    using value_type = PlayerInfo;
    using type       = compo::alloc::VectorContainer<value_type>;

    /*! For local seats the server does not know about */
    static constexpr u32 local_only_idx_base = 0x10000;
    static constexpr u32 bot_idx_base        = 0x1000; /*!< Server-side bots' player indices */

    /*! The biped's coll tag in biped space (feet at the origin, facing
     * +X) */
    using biped_collision_t = CollisionGeometry;

    /*! From the biped tag; the defaults stand in until one is loaded */
    struct biped_shape_t
    {
        f32 radius{0.1f};
        f32 height{0.7f};      /*!< Capsule, end to end */
        f32 eye_height{0.55f}; /*!< Camera above the feet */

        /*! Ground speeds, wu/s, from the graph's move clips */
        f32 run_speed{2.25f};
        f32 back_speed{2.25f};
        f32 strafe_speed{2.25f};
        f32 jump_velocity{2.3f}; /*!< wu/s, from the biped tag */
        f32 crouch_eye_height{0.35f};
        f32 crouch_height{0.5f}; /*!< What it stands up to crouched */
        f32 crouch_time{0.2f};  /*!< Seconds to crouch or stand up */
        f32 crouch_speed{0.5f}; /*!< Ground speeds scale by this crouched */
        f32 hard_death{0.f};    /*!< The unit's hard death threshold, of its body */
        /*! Its ping thresholds, of its body; below 0, it never pings so */
        f32 soft_ping{-1.f};
        f32 hard_ping{-1.f};
        f32 max_slope{0.785398f}; /*!< Steepest ground walked up, radians, from the biped tag */
        /*! How far the camera looks down and up, radians; the cyborg's
         * tag leaves it empty */
        Vecf2 pitch_range{-1.5f, 1.5f};
        /*! The unit's camera marker in the bind pose, and its node */
        Matf4 camera_marker{1.f};
        i32   camera_node{-1};

        /*! Hit shape for bodies that follow a camera; the capsule above is
         * what a biped moves with */
        std::shared_ptr<biped_collision_t const> collision;

        /*! Its animations, and what its feet sound like on each material;
         * from the map loaded as `load_generation` */
        blam::antr::header const* anim_graph{nullptr};
        blam::tag_t const*        footsteps{nullptr};
        blam::tagref_t const*     respawn_effect{nullptr}; /*!< Played where it respawns */
        u32                       load_generation{0};

        f32 eye_offset() const
        {
            return eye_height - height / 2;
        }

        /*! Body origin relative to the camera (the eye) when spawning,
         * dropping it in from just above where it will stand */
        f32 spawn_lift() const
        {
            return 0.25f - eye_offset();
        }

        bool operator==(biped_shape_t const&) const = default;
    };

    std::string name;
    std::string remote;
    u32         player_idx{0};
    u32         seat_idx{0};
    u32         loading_progress{100};
    /*! Their profile's armour colour, an index into PlayerProfile::colors;
     *  none_color without one */
    static constexpr u16 none_color = 0xFFFF;
    u16         color{none_color};

    struct permissions_t
    {
        bool move{true};
        bool camera{true};
        bool freecam{true}; /*!< May leave the body for the free camera */
        bool action{true};  /*!< May act on the world: fire, grab, use, chat */
        bool spawn{true};   /*!< May spawn objects (forge) */
        bool spectator{false}; /*!< Watches only: no body, unseen, unscored */
    } permissions;

    biped_shape_t biped{};

    /*! False while held before spawning */
    bool spawned{true};
    bool suspended{false}; /*!< unit_suspended: held where it is, no gravity */

    /*! The vehicle seat this player sits in, while vehicle != 0 */
    struct
    {
        u64  vehicle{0};
        i16  seat{-1};
        bool driver{false};
        bool exiting{false};
        bool chase{false}; /*!< Seen from behind the vehicle, not the seat */
        bool armed{false}; /*!< The seat lets it fire what it holds */
        Vecf2 pitch_range{-1.5f, 1.5f}; /*!< How far the seat looks down and up */
    } riding;

    /*! What a press of use would do, for the HUD's prompt and the press
     *  itself: board this seat, or swap for this weapon; whichever sits
     *  nearer the centre of the view */
    struct
    {
        u64 vehicle{0};
        i16 seat{-1};
        u64 weapon{0}; /*!< The weapon's entity */
        u64 occupant{0}; /*!< The unit in that seat, asked out of it first */
    } offered;

    /*! The taken seat it asked for, until that is free */
    struct
    {
        u64 vehicle{0};
        i16 seat{-1};
        u64 until{0}; /*!< Tick it gives up on it */
    } asked;

    struct
    {
        bool physics{false};
        /*! Walked by the server from its TickInput, for clients without
         *  physics of their own */
        bool simulated{false};
    } mode;

    /*! Active camouflage, on the body and what it holds */
    bool camouflaged{false};

    /*! Seconds left of each timed powerup */
    struct
    {
        f32 camouflage{0.f};
        f32 speed{0.f};
        f32 vision{0.f};
    } powerups;
    bool night_vision{false}; /*!< A scope's integrated night vision, on while zoomed */
    f32 teleport_flash{0.f}; /*!< A teleporter's flash on its screen: 1 at the hop, fading to 0 */
    /*! Where its recent hurts came from, for a red glow at that edge of its view */
    struct damage_glow_t
    {
        Vecf3 from{0.f};     /*!< Towards the source, world space; zero all round */
        f32   strength{0.f}; /*!< 0 to 1 */
        f32   left{0.f};     /*!< s */
    };
    std::array<damage_glow_t, 4> damage_glows{};
    static constexpr f32         damage_glow_seconds = 1.2f;
    /*! The screen flash of the last damage effect to reach it */
    struct damage_flash_t
    {
        Vecf3 color{0.f};
        u16   type{0};      /*!< blam::damage_effect::screen_flash_type_t */
        u16   priority{0};
        f32   intensity{0.f};
        f32   duration{0.f};
        f32   left{0.f};    /*!< s */
    } damage_flash;

    /*! Double speed scales walking, firing and reloading */
    f32 speed_scale() const
    {
        return powerups.speed > 0.f ? 2.f : 1.f;
    }

    bool crouched{false};
    f32  crouch{0.f}; /*!< Eased toward crouched, 1 all the way down */

    /*! The camera above the feet, as low as the crouch has gone */
    f32 eye_height() const
    {
        return glm::mix(biped.eye_height, biped.crouch_eye_height, crouch);
    }

    f32 eye_offset() const
    {
        return eye_height() - biped.height / 2;
    }

    bool is_remote() const
    {
        return !remote.empty();
    }

    bool bot{false}; /*!< Played here by the AI, with no seat or view */

    /*! A seat on this machine: what it hears is at the listener's ear */
    bool is_local_seat() const
    {
        return !is_remote() && !bot;
    }
};

/*! A unit the scenario's encounters fight with: its squad, and what it is
 *  up to. Inactive on units nobody placed through an encounter */
struct Actor
{
    using value_type = Actor;
    using type       = compo::alloc::VectorContainer<value_type>;

    enum class state_t : libc_types::u8
    {
        idle,     /*!< At its post, watching */
        combat,   /*!< A target in mind: a firing position, bursts */
        pursuit,  /*!< Lost its target: looks where it was last */
        retreat,  /*!< Beaten back: a far position, no shooting */
    };

    enum class order_t : libc_types::u8
    {
        none,    /*!< Its platoon decides */
        attack,  /*!< ai_attack: the attacking positions */
        defend,  /*!< ai_defend: the defending positions */
        retreat, /*!< ai_retreat: back to the defending positions, still fighting */
    };

    libc_types::i16 encounter{-1};
    libc_types::i16 squad{-1};
    libc_types::i16 variant{-1}; /*!< Its actor palette entry, kept across migrations */
    libc_types::u32 actv{0};     /*!< Its variant's tag, when outside any encounter (a vehicle's built-in gunner) */
    bool            migrated{false}; /*!< ai_migrate moved it: it guards its squad's positions, not its post */
    libc_types::i16 maneuver{-1};    /*!< Squad its platoon's maneuver sends it to; scripts move it there */
    bool            no_maneuver{false}; /*!< ai_maneuver_enable false: its platoon's cause won't move it */
    libc_types::i16 idle_state{0};   /*!< blam::scn::ai::state_t it was placed in: patrols, guarding */
    libc_types::i32 move_at{-1};     /*!< The squad move position it patrols toward */
    libc_types::f32 move_wait{0.f};  /*!< Until it walks on from there */
    bool            move_back{false}; /*!< Walking a back-and-forth patrol in reverse */
    libc_types::f32 glance_in{0.f};  /*!< Until it looks somewhere else, idle */
    bool            turning{false};  /*!< Its body is coming round to its facing */
    std::optional<Vecf3> danger{};   /*!< A grenade it is getting away from */
    libc_types::f32 gaze_in{0.f};    /*!< Until its head turns elsewhere, idle */
    libc_types::f32 rest{-1.f};      /*!< Body and shield as it fell asleep, -1 awake */
    std::vector<libc_types::i32> route; /*!< Firing positions to walk through to its goal */
    std::vector<Vecf3>           path;  /*!< Points to walk through to it, off the nav mesh */
    Vecf3           route_goal{};
    Vecf3           stuck_at{};      /*!< Where it was when progress was last checked */
    libc_types::f32 stuck_in{0.f};
    bool            steer_other{false}; /*!< Round obstacles the other way, after stalling */
    libc_types::f32 unstick_in{0.f};    /*!< Stepping sideways out of whatever held it */
    libc_types::f32 strike_in{0.f};     /*!< Until a swing's blow lands */
    bool            swinging{false};    /*!< A swing is under way */
    bool            charging{false};    /*!< Closing to arm's reach to strike */
    bool            berserk{false};     /*!< Charges to strike whatever it holds, until its target is gone */
    Vecf3           burst_aim{};        /*!< Where the burst is aimed now: off the target at first, returning */
    Vecf3           burst_from{};       /*!< The target as the burst tracks it */
    Vecf3           burst_step{};       /*!< A Flood's sweep across the target, by shot */
    libc_types::f32 spread{0.f};        /*!< Its gun's error from held fire, 0 to 1 of the error angles */
    libc_types::f32 hurt_body{-1.f};    /*!< Its body a frame ago, for what a blow took; -1 unknown */
    libc_types::u64 stuck_by{0};        /*!< The grenade stuck on it it has noticed */
    libc_types::u64 dodged{0};          /*!< The last grenade it chose whether to dodge */
    f32             dodge_in{0.f};      /*!< s left getting away from dodge_from */
    Vecf3           dodge_from{};
    libc_types::u8  dodges{0};          /*!< Dodges begun, which its animation follows */
    bool            diving{false};      /*!< The dodge is from a grenade, not a shot */
    f32             evade_in{0.f};      /*!< s until it sidesteps another shot */
    bool            leaping{false};     /*!< In the air, at its target */
    Vecf3           leap{};             /*!< How it left the ground, wu/s */
    f32             leap_time{0.f};     /*!< s into the leap */
    f32             leap_in{0.f};       /*!< s until it considers another */
    bool            fallen{false};      /*!< Its death has been seen by those it led */
    bool            panicking{false};   /*!< Fleeing in a panic: it runs in its flee stance */
    bool            toughened{false};   /*!< Its vitality scaled for the difficulty */
    std::optional<Vecf3> walk_to{};     /*!< A command list's go-to, walked by its routes */
    std::optional<Vecf3> shoot_at{};    /*!< A command list's shoot, fired at by its held gun */
    bool                 breaking_off{false}; /*!< Driving: past the target, it runs out before coming round */
    std::optional<Vecf3> drive_aim{};         /*!< Driving: where it steers, turned toward its goal at a rate */
    f32                  walk_best{0.f};  /*!< Nearest it has got to walk_to, wu */
    f32                  walk_stall{0.f}; /*!< s since it last got nearer */
    bool                 walk_done{false}; /*!< walk_to given up as out of reach */
    libc_types::f32 walk_radius{.35f};
    libc_types::f32 taunt_in{0.f};      /*!< Until it crows over a kill, 0 = none due */
    libc_types::f32 idle_line_in{0.f};  /*!< Until its next idle line: the Flood's grunts and groans */
    bool            timed{false};       /*!< Its squad's timer is set up */
    bool            delay_running{false};
    bool            delay_up{false};    /*!< The timer just ran out */
    libc_types::f32 delay{0.f};         /*!< Its squad's timer: seconds it holds its post */
    bool            taunt_player{false}; /*!< The kill was a player */
    libc_types::u16 team{0}; /*!< blam::scn::unit::team_t */
    bool            scripted{false}; /*!< A command list or recording has it */
    bool            may_fight{false}; /*!< Its command list lets it break off for an enemy */
    bool            release{false};   /*!< It saw one: the list is to let it go */
    bool            braindead{false}; /*!< ai_braindead: stands and does nothing */
    bool            blind{false};
    bool            deaf{false};
    bool            follow_players{false}; /*!< ai_follow_target_players: allies follow them, enemies hunt them */
    libc_types::u64 follow_leader{0};      /*!< ai_follow_target_ai: idle, it keeps near this actor */
    f32             follow_distance{3.f};  /*!< wu, ai_follow_distance */
    bool            no_melee{false};       /*!< object_set_melee_attack_inhibited */
    bool            no_ranged{false};      /*!< object_set_ranged_attack_inhibited */
    order_t         order{order_t::none};
    state_t         state{state_t::idle};

    libc_types::u64 target{0};
    Vecf3           last_seen{};       /*!< Where the target was last in view */
    libc_types::f32 seen_ago{1e9f};    /*!< Seconds since the target was in view */
    Vecf3           post{};            /*!< Its starting location */
    libc_types::i32 position{-1};      /*!< Firing position it goes for */
    Vecf3           goal{};
    bool            moving{false};
    bool            covering{false};   /*!< Down behind a position the target cannot see */
    libc_types::f32 look_in{0.f};      /*!< Until the next perception */
    libc_types::f32 fire_in{0.f};      /*!< Until the next shot or burst */
    libc_types::i32 burst_left{0};     /*!< Shots left in the burst */
    libc_types::f32 stance_in{0.f};    /*!< Until the crouch or stand ends */
    libc_types::f32 state_in{0.f};     /*!< Until a timed state ends */
    libc_types::u8  searched{0};       /*!< Positions searched since it lost its target */
    libc_types::f32 reposition_in{0.f};
    libc_types::i16 grenades{-1};      /*!< Left to throw, -1 = not yet dealt */
    libc_types::f32 grenade_in{0.f};   /*!< Until the next throw is considered */
    bool            dropped{true};     /*!< Dead and its belongings let go; found dead, it has none */
    bool            keeps_items{false}; /*!< unit_doesnt_drop_items: dies with them */
    libc_types::u64 stocked{0};        /*!< The held weapon given its drop ammunition */
    libc_types::f32 melee_in{0.f};
    bool            dormant{false};     /*!< Far from every player, idle until one nears */
    libc_types::u64 board{0};           /*!< ai_go_to_vehicle: the vehicle it runs to */
    libc_types::f32 board_radius{1.5f}; /*!< Near enough to be seated */
    blam::bl_string board_seat{};       /*!< The seat it takes there */

    bool active() const
    {
        return encounter >= 0 || actv != 0;
    }
};

struct debounced_button_t
{
    bool current{false};
    bool previous{false};

    debounced_button_t& operator|=(bool input)
    {
        current |= input;
        return *this;
    }
    debounced_button_t& operator=(bool input)
    {
        current = input;
        return *this;
    }

    operator bool() const
    {
        return current && !previous;
    }

    void frame_end()
    {
        previous = current;
        current  = false;
    }

    /* Held, it presses again after a moment, and later faster. `held` is how
     * long it has been, kept by the caller; call once a frame */
    bool repeats(libc_types::f32& held, libc_types::f32 dt) const
    {
        constexpr libc_types::f32 after = .4f, every_slow = .12f, fast_after = 1.6f, every_fast = .04f; /* s */
        libc_types::f32 const before = held;
        held = current ? held + dt : 0.f;
        if(held < after)
            return false;
        libc_types::f32 const every = held < fast_after ? every_slow : every_fast;
        return std::floor((held - after) / every) != std::floor((before - after) / every);
    }
};

struct PlayerInput
{
    using value_type = PlayerInput;
    using type       = compo::alloc::VectorContainer<value_type>;

    enum class input_mode_t
    {
        game,
        menu,
        chat, /*!< Typing a chat line: no play, no menu */
    } input_mode{input_mode_t::game};

    StandardCamera::Reg keys; /*!< held keys, from KeyboardInput */
    libc_types::u32 mouse_buttons{0};
    Vecf2 look_delta{};       /*!< accumulated look; zeroed once applied */
    /*! Radians looked per mouse count, or per pixel a finger drags */
    libc_types::f32 mouse_speed{compile_info::platform::is_android ? .01f : .0025f};
    Vecf3 movement{};
    f32   accel{1.f}; /*!< speed modifier chosen by the source */

    // Menu
    debounced_button_t start{};
    debounced_button_t accept{};
    debounced_button_t back{};
    debounced_button_t cancel{}; /*!< B in play, for prompts that name it */
    debounced_button_t option{};
    debounced_button_t option_2{};
    debounced_button_t copy{};
    debounced_button_t pick_map{};
    debounced_button_t up{};
    debounced_button_t down{};
    debounced_button_t left{};
    debounced_button_t right{};
    debounced_button_t jump{}; /*!< Press edge; the controller keeps it */
    debounced_button_t swap{};   /*!< Switch weapons */
    debounced_button_t reload{};
    debounced_button_t grenade{};
    debounced_button_t grenade_switch{};
    debounced_button_t melee{};
    debounced_button_t zoom{};
    debounced_button_t flashlight{}; /*!< Toggles the body's flashlight */
    bool               crouch{false}; /*!< Held */
    debounced_button_t crouch_press{};
    bool               crouch_toggle{false}; /*!< The profile's: a press crouches until the next */
    /*! The profile's stick and button layouts: the Xbox's, then ours */
    enum class stick_layout_t : u16
    {
        normal,
        southpaw,
        legacy,          /*!< Left: forward and turn; right: strafe and pitch */
        legacy_southpaw,
        one_stick,       /*!< Left: forward and turn; held left bumper pitches instead */
    };
    enum class button_layout_t : u16
    {
        normal,
        southpaw,
        jumpy,
        boxer,
        green_thumb,
        bumper_jumper,
    };
    stick_layout_t  stick_layout{stick_layout_t::normal};
    button_layout_t button_layout{button_layout_t::normal};
    bool               crouch_latched{false};
    bool               scores{false}; /*!< Held: the scoreboard */

    /*! How long use is held to swap for the weapon on offer */
    static constexpr libc_types::u32 swap_hold_ticks = 8;
    f32  use_held{0.f};       /*!< Seconds a pad's use and reload button is down */
    bool use_may_swap{false}; /*!< Pressed with a weapon on offer: only a tap reloads */

    /*! What the player wants, for whatever their input is routed to */
    struct intent_t
    {
        Vecf2 move{};       /*!< Forward and right, camera-relative, |move| <= 1 */
        f32   throttle{0.f}; /*!< Forward is positive */
        f32   steer{0.f};    /*!< Right is positive */
        bool  use{false};    /*!< Held: enter or leave a vehicle */
        bool  grab{false};   /*!< Held: forge grab */
        bool  fire{false};   /*!< Held: pull the trigger */
        bool  fire2{false};  /*!< Held: a mounted gun's second trigger */
        bool  jump{false};   /*!< Wanted; cleared once taken or stale */
        bool  swap{false};   /*!< Pressed: switch weapons; cleared once taken */
        bool  reload{false}; /*!< Pressed; cleared once taken */
        bool  grenade{false};        /*!< Pressed: throw; cleared once taken */
        bool  grenade_switch{false}; /*!< Pressed; cleared once taken */
        bool  melee{false};          /*!< Pressed; cleared once taken */
        bool  zoom{false};           /*!< Pressed; cleared once taken */
        libc_types::u8 light{0};     /*!< Flashlight presses so far; readers keep the count they saw */
        bool  crouch{false};         /*!< Held */
        Vecf2 forge_turn{};          /*!< Forge, LB + d-pad: right and up turn the carried object */
        f32   forge_grow{0.f};       /*!< Forge, LB + right stick: up grows the carried object */
    } intent;

    std::optional<intent_t> driven; /*!< A bot's, taken in place of the devices' */

    std::optional<Vecf3> position; /*!< teleport target */
    std::optional<Quatf> rotation; /*!< absolute orientation */

    // TODO: Add more inputs later

    void frame_end()
    {
        start.frame_end();
        option.frame_end();
        option_2.frame_end();
        copy.frame_end();
        pick_map.frame_end();
        cancel.frame_end();
        back.frame_end();
        accept.frame_end();
        left.frame_end();
        right.frame_end();
        up.frame_end();
        down.frame_end();
        jump.frame_end();
        swap.frame_end();
        reload.frame_end();
        grenade.frame_end();
        grenade_switch.frame_end();
        melee.frame_end();
        zoom.frame_end();
        flashlight.frame_end();
        crouch_press.frame_end();
    }
};

struct PlayerCamera
{
    using value_type = PlayerCamera;
    using type       = compo::alloc::VectorContainer<value_type>;

    using camera_t = typing::vectors::scene::camera<f32>;

    StandardCameraOpts camera_opts{};
    StandardCamera     camera_{};
    camera_t           camera{};

    struct
    {
        ControllerOpts     opts{};
        std::optional<i32> index{};
    } controller;

    struct
    {
        bool enabled{false};
    } keyboard;

    struct
    {
        Vecf2 movement_plane; /*!< Physics impulse movement
                               * forward = normalized to ground level */
        Vecf3 movement;       /*!< Freecam instant movement
                               * forward = camera forward */
    } inputs;

    /*! Where the view is drawn from, off the eye: the dead look at their
     *  body from behind it */
    Vecf3 view_offset{};
    /*! Where the dead fly about to watch, their body left where it lies */
    std::optional<Vecf3> spectating{};

    /*! The eye, wherever it has gone without the body */
    Vecf3 seen_from() const
    {
        return spectating.value_or(camera.position);
    }

    /*! A shot's kick and shake, and the first-person model's sway; off the
     *  look, so aim is untouched */
    struct
    {
        Vecf3 turn{};   /*!< Pitch, yaw, roll; radians */
        Vecf3 shift{};  /*!< Eye, in view space: right, up, back */
        Vecf3 weapon{}; /*!< First-person models, in their space */
    } kick;

    Matf4 matrix{};
    Matf4 rotation{};

    /*! Where the eye was a tick ago, for a body-driven camera */
    std::optional<Vecf3> tick_eye{};
    /*! Where the eye is drawn this frame, between ticks if it moves on them */
    Vecf3 drawn_eye{};

    /*! Where `matrix` looks from: what pairs with it in shading */
    Vecf3 view_eye() const
    {
        return drawn_eye + view_offset;
    }

    /*! A cutscene's camera, drawn instead while set */
    struct cinematic_t
    {
        Vecf3 position{};
        Quatf rotation{1.f, 0.f, 0.f, 0.f};
        f32   fov{70.f}; /*!< degrees */
        u64   relative_to{0}; /*!< position and rotation in its space */
        bool  theater{false}; /*!< A film's free camera: the body plays on beneath it */
        bool  pinned{false};  /*!< A dummy plug's: scripts leave it alone */
        Matf4 view{1.f};      /*!< A free camera's view rotation; the body keeps `rotation` */
    };
    std::optional<cinematic_t> cinematic;
    /*! Looking through a scope: no first-person view */
    bool scoped{false};
    /*! The whole window's aspect, which a cutscene is drawn at, and this
     *  seat's share of it in split screen */
    f32 screen_aspect{0.f};
    f32 split_aspect{0.f};

    bool left_out{false}; /*!< No view or part in the game: a spectator's other seats */
    i32  watched{-1};     /*!< The player a spectator's camera orbits, -1 for nobody */

    bool is_active() const
    {
        return !left_out && (keyboard.enabled || controller.index.has_value());
    }
};

/*! The local seat a cutscene plays on, alone and full screen in place of
 *  the split: while one plays the first seat, else the first whose camera a
 *  cutscene holds */
template<typename Proxy>
std::optional<u32> cutscene_seat(Proxy& p, bool playing)
{
    std::optional<u32> seat;
    for(auto ent : p.template select<PlayerCamera, PlayerInfo>())
    {
        auto const& cam  = ent.template get<PlayerCamera>();
        auto const& info = ent.template get<PlayerInfo>();
        if(!info.is_remote() && cam.is_active() && (playing || cam.cinematic) &&
           (!seat || info.seat_idx < *seat))
            seat = info.seat_idx;
    }
    return seat;
}

/*! Whether a player's biped is drawn and animated, riders included */
inline bool biped_shown(
    PlayerInfo const& info, PlayerCamera const& cam, NetworkInfo const& net)
{
    if(!info.spawned)
        return false;
    if(info.is_remote())
        return net.connected && info.loading_progress >= 100;
    return cam.is_active() || info.bot;
}

/*! A local seat nobody plays: its body is hidden and out of play */
inline bool seat_unused(PlayerInfo const& info, PlayerCamera const& cam)
{
    return info.is_local_seat() && !cam.is_active();
}

/*! Whether a player's biped also has a collision body */
inline bool biped_in_play(
    PlayerInfo const& info, PlayerCamera const& cam, NetworkInfo const& net)
{
    return info.riding.vehicle == 0 && biped_shown(info, cam, net);
}

/*! A unit's body and shield, as fractions of its coll tag's maxima */
struct BipedStatus
{
    using value_type = BipedStatus;
    using type = compo::alloc::VectorContainer<BipedStatus>;

    f32  body{1.f};
    f32  shield{1.f};
    bool dead{false};
    /*! Seconds before the shield starts to come back */
    f32 stunned{0.f};
    /*! Slowed by damage (jpt stun), 0 to 1, easing off over stun_time */
    f32 stun{0.f};
    f32 stun_time{0.f};
    /*! What is left of its turning speed */
    f32 turn_scale() const
    {
        return 1.f - stun;
    }
    /*! The "recent shield damage" export, 1 at a blow and fading */
    f32 recent_shield{0.f};
    /*! What it takes damage by; none and it can't be hurt */
    blam::coll::header const* coll{nullptr};
    /*! Scripts may change what it can have, in points (below 0, its coll
     *  tag's), or keep it from harm */
    f32  max_body{-1.f};
    f32  max_shield{-1.f};
    bool invulnerable{false};
    /*! An over shield: shield above 1 lost per second */
    f32 overcharge_decay{0.f};
    /*! The killing blow, which picks the death animation: the way it went
     *  (none known when zero), and how it struck */
    Vecf3                          blow{};
    libc_types::u8                 blow_flags{0};
    static constexpr libc_types::u8 blow_hard = 0x1, blow_head = 0x2, blow_high = 0x4, blow_feign = 0x8;
    /*! Playing dead: seconds until it is back on its feet, the last of them
     *  spent getting up */
    f32                  felled{0.f};
    bool                 feigned{false}; /*!< It has played dead before */
    static constexpr f32 rise_time = 1.f;
    /*! Down and passing for dead, not yet getting up */
    bool lies_dead() const
    {
        return dead || ((blow_flags & blow_feign) != 0 && felled > rise_time);
    }
    /*! Of the body, lost lately and not yet flinched hard from */
    f32 recent_body{0.f};
    /*! Blows it flinched from, by `blow`: a new one plays its ping */
    libc_types::u8 pings{0};
    /*! Its flashlight is on: the "integrated light power" input */
    bool light{false};
    /*! Body taken through each coll region, and the regions blown off */
    std::array<f32, 8> region_damage{};
    libc_types::u8     maimed{0};

    /*! What an over shield charges the shield to */
    static constexpr f32 over_shield = 3.f;

    f32 maximum_body() const
    {
        return max_body >= 0.f ? max_body : coll ? coll->maximum_body_vitality : 0.f;
    }

    f32 maximum_shield() const
    {
        return max_shield >= 0.f ? max_shield : coll ? coll->maximum_shield_vitality : 0.f;
    }
};

struct BipedEquipment
{
    using value_type = BipedEquipment;
    using type = compo::alloc::VectorContainer<BipedEquipment>;

    // We need the biped reference to check
    // certain params related to weapons and equipment
    blam::scn::biped const* biped{nullptr};
    struct weapon_t
    {
        /*! Halo 1's tag, null for another game's weapon */
        blam::scn::weapon const* weapon{nullptr};
        blam::tag_t const*       tag{nullptr};
        GameTag<blam::tag_class_t::weap> id{};
        /*! Its third-person model, in the biped's hand */
        u64 held{0};
        u16 rounds_loaded{0};
        u16 rounds_total{0};
        f32  heat{0.f};        /*!< 1 is the tag's overheat threshold's scale */
        f32  age{0.f};         /*!< Battery spent, 0 to 1 */
        bool overheated{false}; /*!< Venting until it cools to recovery */
        bool charged{false};    /*!< Its trigger held to a full charge */
        /*! Seconds a reload takes where the magazine leaves it to the
         * first-person animation (Halo 2 and 3) */
        f32 reload_length{0.f};
        bool charging{false};   /*!< Its trigger held, charging or charged */
        f32  charge{0.f};       /*!< How far an actor has charged it, 0 to 1 */
        /*! Its object functions' outputs: what its holder may import */
        std::array<f32, 4> exports{{-1.f, -1.f, -1.f, -1.f}};
    };
    struct equipment_t
    {
        /*! Halo 1's tag, null for another game's equipment */
        blam::scn::equipment const* equip{nullptr};
        blam::tag_t const*          tag{nullptr};
        GameTag<blam::tag_class_t::eqip> id{};
        u16                         most{0}; /*!< What can be carried */
        u16                         left{0};
        std::chrono::seconds        time_left{};
    };
    std::array<weapon_t, 2>  weapons;
    /*! What does not count toward the two (a flag, a ball): in the hand
     *  over them, which are kept */
    weapon_t                 objective;
    std::vector<equipment_t> equipment; // grenades, powerups
    u16 grenade{0}; /*!< The equipment entry thrown, and counted on the HUD */
    /*! The map the pointers above point into */
    u32  load_generation{0};
    bool reloading{false}; /*!< The held weapon, as everyone sees it */
    f32  reload_progress{0.f}; /*!< How far through its reload, 0 to 1 */
    u16  reloads{0};       /*!< Reloads begun; a shell at a time begins one per shell */
    u16  shots{0};         /*!< Shots fired, counting up; a view model fires on a change */
    bool throwing{false};  /*!< A grenade, from wind-up to recovery */
    u8   zoom{0};          /*!< The held weapon's zoom level, 0 = none */
    u8   gates{0};         /*!< A gravity rifle's open gates, as everyone sees them */
    libc_types::i8 aimed{0}; /*!< What the reticle rests on: 1 an enemy, -1 a friend */
    u64            aimed_unit{0}; /*!< The unit it rests on */

    /*! The weapon in hand, any game's */
    weapon_t const* drawn(u32 generation) const
    {
        if(generation != load_generation)
            return nullptr;
        return objective.id.valid() ? &objective : weapons[0].id.valid() ? &weapons[0] : nullptr;
    }

    /*! The weapon in hand, if it is Halo 1's */
    weapon_t const* held(u32 generation) const
    {
        if(generation != load_generation)
            return nullptr;
        return objective.weapon ? &objective : weapons[0].weapon ? &weapons[0] : nullptr;
    }
    weapon_t* held(u32 generation)
    {
        return const_cast<weapon_t*>(std::as_const(*this).held(generation));
    }
};

/*! Rides a node of another entity's pose, e.g. a weapon in a hand */
struct HeldObject
{
    using value_type = HeldObject;
    using type       = compo::alloc::VectorContainer<value_type>;

    u64   holder{0};
    i32   node{-1};
    Matf4 offset{1}; /*!< Bind-pose marker on the holder */
    bool  shown{true};
};

/*! Follows another entity each frame (a player's eye) */
struct Attachment
{
    using value_type = Attachment;
    using type       = compo::alloc::VectorContainer<value_type>;

    u64   parent{0};
    Matf4 offset{1};
};

/* A rider sees its own body only from a chase camera's seat */
inline bool watches_from_behind(PlayerInfo const& rider)
{
    return rider.riding.vehicle != 0 && rider.riding.chase;
}

/* A dead player's camera has backed out of its body: inside it, the head
 * would fill the view */
template<class Proxy>
inline bool clear_of_body(Proxy& p, u64 entity)
{
    auto const* cam = p.template get<PlayerCamera>(entity);
    return !cam || cam->spectating || glm::length(cam->view_offset) >= .5f;
}

/*! The rotation a seat is seen through: a film's free camera, else its own */
inline Matf4 const& view_rotation(PlayerCamera const& cam)
{
    return cam.cinematic && cam.cinematic->theater ? cam.cinematic->view : cam.rotation;
}

struct CameraLerp
{
    using value_type = CameraLerp;
    using type       = compo::alloc::VectorContainer<CameraLerp>;

    struct lerp_t
    {
        Vecf3 p1, p2; /*!< from, to */
        Quatf r1, r2; /*!< target rotation, blended with slerp */
        std::chrono::milliseconds remaining_time;
        std::chrono::milliseconds total_time;
        /*! Velocity it starts with, over the whole lerp: a lerp that cuts
         *  into another carries on its motion instead of turning sharply */
        Vecf3 v1{};
        f32   fov1{0.f}, fov2{0.f};
        bool  cinematic{false};
        u64   relative_to{0};
    };

    std::vector<lerp_t> lerps;
};

struct SoundEffects
{
    using value_type = SoundEffects;
    using type       = compo::alloc::VectorContainer<value_type>;

    std::vector<generation_idx_t> tracks; /* sound effects/music to play */
};

enum ObjectTags : u64
{
    ObjectScenery      = 0x1,
    ObjectEquipment    = 0x2,
    ObjectVehicle      = 0x4,
    ObjectBiped        = 0x8,
    ObjectDevice       = 0x10,
    ObjectLightFixture = 0x20,
    ObjectControl      = 0x40,
    ObjectSkybox       = 0x80,
    ObjectObject       = 0x1000,
    ObjectUnit         = ObjectObject << 1,
    ObjectMod2         = 0x10000,
    ObjectBsp          = ObjectMod2 << 1,

    ObjectScriptObject    = 0x100000,
    ObjectTriggerVolume   = ObjectScriptObject << 1,
    ClusterNode           = ObjectScriptObject << 2,
    PositioningStatic     = 0x1000000,
    PositioningDynamic    = PositioningStatic << 1,
    PositioningBackground = PositioningStatic << 2,
    ObjectGC              = 0x8000000, /* Erased on map load */
    PlayerBiped           = 0x10000000,

    SubObjectMask   = 0x00FFFFF,
    PositioningMask = 0xF000000,
};

namespace shared_recipes {
static const auto player_recipe = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<PlayerInfo>(),
            compo::type_hash_v<NetworkInfo>(),
            compo::type_hash_v<PlayerCamera>(),
            compo::type_hash_v<CameraLerp>(),
            compo::type_hash_v<PlayerInput>(),
            compo::type_hash_v<SoundEffects>(),
            compo::type_hash_v<PhysicsData>(),
            compo::type_hash_v<DebugDraw>(),
            compo::type_hash_v<BipedStatus>(),
            compo::type_hash_v<BipedEquipment>(),

            compo::type_hash_v<Model>(),
            compo::type_hash_v<Visibility>(),
            compo::type_hash_v<AnimationPlayback>(),
        },
    .tags = PlayerBiped | PositioningDynamic,
};

/* Drawn in the first-person passes, for one seat only */
static const auto first_person_model = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<Attachment>(),
            compo::type_hash_v<Model>(),
            compo::type_hash_v<Visibility>(),
            compo::type_hash_v<AnimationPlayback>(),
        },
    .tags = ObjectGC,
};

static const auto skybox_model = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<WorldInfo>(),
            compo::type_hash_v<Model>(),
            compo::type_hash_v<Visibility>(),
        },
    .tags = ObjectSkybox | ObjectGC,
};

static const auto skybox_submodel = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<SubModel>(),
            compo::type_hash_v<DrawState>(),
            compo::type_hash_v<ShaderData>(),
            compo::type_hash_v<MeshTrackingData>(),
        },
    .tags = ObjectSkybox | ObjectMod2 | ObjectGC,
};

static const auto bsp = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<BspReference>(),
            compo::type_hash_v<DrawState>(),
            compo::type_hash_v<DepthInfo>(),
            compo::type_hash_v<ShaderData>(),
            compo::type_hash_v<Visibility>(),
        },
    .tags = ObjectBsp | ObjectGC,
};

static const auto model = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<DepthInfo>(),
            compo::type_hash_v<Model>(),
            compo::type_hash_v<NetworkInfo>(),
            compo::type_hash_v<ObjectSpawn>(),
            compo::type_hash_v<Visibility>(),
        },
    .tags = ObjectGC,
};

/* An object held by a player biped */
static const auto held_model = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<DepthInfo>(),
            compo::type_hash_v<HeldObject>(),
            compo::type_hash_v<Model>(),
            compo::type_hash_v<Visibility>(),
        },
    .tags = PositioningDynamic | ObjectGC,
};

static const auto multiplayer_spawn = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<DepthInfo>(),
            compo::type_hash_v<Model>(),
            compo::type_hash_v<MultiplayerSpawn>(),
            compo::type_hash_v<NetworkInfo>(),
            compo::type_hash_v<Visibility>(),
        },
    .tags = ObjectGC,
};

static const auto submodel = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<MeshTrackingData>(),
            compo::type_hash_v<ShaderData>(),
            compo::type_hash_v<SubModel>(),
            compo::type_hash_v<DrawState>(),
        },
    .tags = ObjectMod2 | ObjectGC,
};

static const auto gc_marker = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<DebugDraw>(),
        },
    .tags = ObjectGC,
};

static const auto trigger_volume = compo::EntityRecipe{
    .components =
        {
            compo::type_hash_v<DebugDraw>(),
            compo::type_hash_v<TriggerVolume>(),
        },
    .tags = ObjectScriptObject | ObjectTriggerVolume | ObjectGC,
};

} // namespace shared_recipes
