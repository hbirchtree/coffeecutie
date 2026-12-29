#pragma once

#include "collision.h"
#include "model.h"
#include "objects.h"

namespace blam::elegy {

/*! A cubemap sampled for a cluster: where, and which image of the BSP's cubemap bitmap */
struct cluster_cubemap_t
{
    be<Vecf3> position;
    be<i16>   scenario_cubemap;
    be<i16>   bitmap_index;
};

static_assert(sizeof(cluster_cubemap_t) == 0x10);

/*! A cluster's decorators of one set, a run of one instance buffer */
struct decorator_group_t
{
    be<i16>   placement_count;
    i8        set;             /*!< Into structure_bsp_t::decorator_sets */
    i8        instance_buffer; /*!< Into the decorator geometry's vertex buffers */
    be<i32>   instance_offset; /*!< Byte offset of the first instance in the buffer */
    be<Vecf3> bounds_minimum;
    be<f32>   sphere_radius;
    be<Vecf3> position_step; /*!< World size of one step of the u16 positions */
    be<Vecf3> sphere_center;
};

static_assert(sizeof(decorator_group_t) == 0x30);

struct acoustics_t;

struct cluster_t
{
    std::array<bounds_f, 3>           bounds;
    i8                                sky;
    i8                                atmosphere;
    i8                                camera_fx;
    u8                                unknown_0;
    block_index<acoustics_t>          acoustics; /*!< Into structure_bsp_t::acoustics */
    be<i16>                           acoustics_sound_cluster;
    be<i16>                           background_sound;
    be<i16>                           sound_environment;
    be<i16>                           weather;
    be<i16>                           background_sound_cluster;
    be<i16>                           reverb_sound_cluster;
    be<i16>                           first_decal;
    be<i16>                           decal_count;
    be<u16>                           flags;
    std::array<u32, 3>                predicted_resources;
    tag_block<be<i16>>                portals;
    std::array<u8, 0x48>              collision;
    tag_block<std::array<u8, 0x40>>   collision_mopp;
    block_index<mesh_t>               mesh;
    u16                               unknown_1;
    tag_block<i8>                     seam_indices;
    tag_block<decorator_group_t>      decorator_groups;
    tag_block<std::array<u8, 0x1>>    unknown_2;
    tag_block<std::array<u8, 0x4>>    pvs_bound_objects;
    tag_block<cluster_cubemap_t>      cubemaps;
};

static_assert(offsetof(cluster_t, portals) == 0x3C);
static_assert(offsetof(cluster_t, collision_mopp) == 0x90);
static_assert(offsetof(cluster_t, mesh) == 0x9C);
static_assert(offsetof(cluster_t, pvs_bound_objects) == 0xC4);
static_assert(sizeof(cluster_t) == 0xDC);

struct instanced_geometry_definition_t;

/*! A placement of an instanced_geometry_definition_t */
enum class instance_flags_t : u16
{
    none                       = 0x0,
    not_in_lightprobes         = 0x1,
    render_only                = 0x2, /*!< Seen, never collided with (vistas) */
    does_not_block_aoe_damage  = 0x4,
    collidable                 = 0x8,
    decal_spacing              = 0x10,
};
C_FLAGS(instance_flags_t, u16);

struct instanced_geometry_t
{
    be<f32>                                       scale;
    be<Vecf3>                                     forward;
    be<Vecf3>                                     left;
    be<Vecf3>                                     up;
    be<Vecf3>                                     position;
    block_index<instanced_geometry_definition_t> definition;
    be<instance_flags_t>                          flags;
    be<i16>                                       lightmap_texcoords;
    u16                                           unknown_0;
    be<i16>                                       subcluster_bitvector;
    be<i16>                                       render_number;
    be<Vecf3>                                     sphere_center;
    be<f32>                                       sphere_radius;
    be<i32>                                       checksum;
    string_id                                     name;
    be<u16>                                       pathfinding_policy;
    be<u16>                                       lightmapping_policy;
    be<f32>                                       lightmap_resolution_scale;
    tag_block<std::array<u8, 0x70>>               physics;
    std::array<u32, 3>                            unknown_1;

    /*! Its definition's space to the world: scaled basis and position */
    Matf4 transform() const;
};

static_assert(offsetof(instanced_geometry_t, definition) == 0x34);
static_assert(offsetof(instanced_geometry_t, name) == 0x54);
static_assert(sizeof(instanced_geometry_t) == 0x78);

/*! Seam between this BSP and another, shared by edge and cluster */
struct seam_identifier_t
{
    std::array<u8, 0x10>            id;
    tag_block<be<i32>>              edges;
    tag_block<std::array<u8, 0x10>> clusters;
};

static_assert(sizeof(seam_identifier_t) == 0x28);

struct collision_material_t
{
    tag_reference<> render_method;
    be<i16>       global_material;
    be<i16>       conveyor_surface;
    be<i16>       seam_mapping; /*!< Seals the BSP at this seam, -1 if not a sealer */
    u16           unknown_0;

    inline bool seam_sealer() const
    {
        return seam_mapping.value() >= 0;
    }
};

static_assert(sizeof(collision_material_t) == 0x18);

enum class portal_flags_t : u32
{
    none             = 0x0,
    ai_cant_hear     = 0x1,
    one_way          = 0x2,
    door             = 0x4,
    no_way           = 0x8,
    one_way_reversed = 0x10,
    no_one_can_hear  = 0x20,
};
C_FLAGS(portal_flags_t, u32);

/*! A convex opening between two clusters, on a collision plane */
struct cluster_portal_t
{
    be<i16>              back_cluster;
    be<i16>              front_cluster;
    be<i32>              plane;
    be<Vecf3>            centroid;
    be<f32>              bounding_radius;
    be<portal_flags_t>   flags;
    tag_block<be<Vecf3>> vertices;
};

static_assert(offsetof(cluster_portal_t, vertices) == 0x1C);
static_assert(sizeof(cluster_portal_t) == 0x28);

/*!
 * \brief scenario_structure_bsp ("sbsp"), the parts that place geometry.
 * Its own render geometry ships stripped: the lightmapper moves it to the
 * scenario_lightmap (sLdT) tag, which also has the meshes clusters and
 * instances index.
 */
/*! A cluster's sound: its looping background and reverb */
struct acoustics_t
{
    string_id       name;
    tag_reference<> sound_environment;
    be<f32>         cutoff_distance;
    be<f32>         interpolation_speed;
    tag_reference<> background_sound;     /*!< lsnd */
    tag_reference<> inside_cluster_sound; /*!< lsnd, only heard inside the cluster */
    be<f32>         background_cutoff_distance;
    be<u32>         scale_flags; /* TODO: flags */
    be<f32>         interior_scale;
    be<f32>         portal_scale;
    be<f32>         exterior_scale;
    be<f32>         interpolation_time;
};

static_assert(offsetof(acoustics_t, background_sound) == 0x1C);
static_assert(sizeof(acoustics_t) == 0x54);

struct structure_bsp_t
{
    static constexpr tag_class_t tag_class = tag_class_t::sbsp;

    be<i32>                               import_checksum;
    be<i32>                               import_version;
    string_id                             name;
    tag_block<seam_identifier_t>          seams;
    tag_block<std::array<be<i16>, 2>>     edge_to_seam_edge;
    tag_block<collision_material_t>       collision_materials;
    /*! Collision leaf -> cluster, -1 for none */
    tag_block<i8>                         leaves;
    std::array<bounds_f, 3>               world_bounds;
    tag_block<coll::structure_surface_t>  structure_surfaces;
    tag_block<coll::surface_triangle_t>   surface_triangles;
    tag_block<cluster_portal_t>           cluster_portals;
    std::array<u8, 0x3C>                  unknown_0;
    tag_block<cluster_t>                  clusters;
    tag_block<geometry_material_t>        materials;
    std::array<u8, 0x3C>                  unknown_1;
    tag_block<acoustics_t>                acoustics;
    std::array<u8, 0x9C>                  unknown_4;
    tag_block<instanced_geometry_t>       instances;
    tag_block<tag_reference<>>              decorator_sets;
    render_geometry_t                     decorator_geometry;
    std::array<u8, 0x94>                  unknown_2;
    render_geometry_t                     geometry;
    tag_block<std::array<u8, 0x14>>       widgets;
    std::array<u32, 3>                    raw_resources;
    datum_index                           tag_resources;
    u32                                   unknown_3;
    be<i32>                               use_resource_items;
};

static_assert(offsetof(structure_bsp_t, leaves) == 0x30);
static_assert(offsetof(structure_bsp_t, structure_surfaces) == 0x54);
static_assert(offsetof(structure_bsp_t, cluster_portals) == 0x6C);
static_assert(offsetof(structure_bsp_t, clusters) == 0xB4);
static_assert(offsetof(structure_bsp_t, materials) == 0xC0);
static_assert(offsetof(structure_bsp_t, acoustics) == 0x108);
static_assert(offsetof(structure_bsp_t, instances) == 0x1B0);
static_assert(offsetof(structure_bsp_t, decorator_geometry) == 0x1C8);
static_assert(offsetof(structure_bsp_t, geometry) == 0x2E0);
static_assert(offsetof(structure_bsp_t, tag_resources) == 0x37C);

/*! One instance definition: its collision and its mesh */
struct instanced_geometry_definition_t
{
    be<i32>                                   checksum;
    be<Vecf3>                                 sphere_offset;
    be<f32>                                   sphere_radius;
    coll::collision_bsp_t                     collision;
    resource_block<std::array<u8, 1>>         unknown_1;
    resource_block<coll::mopp_code_t>         mopp_codes;
    resource_block<std::array<u8, 1>>         unknown_2;
    resource_block<coll::structure_surface_t> structure_surfaces;
    resource_block<coll::surface_triangle_t>  surface_triangles;
    block_index<mesh_t>                       mesh;
    block_index<compression_t>                compression;
    be<f32>                                   unknown_0;
};

static_assert(offsetof(instanced_geometry_definition_t, mopp_codes) == 0x80);
static_assert(offsetof(instanced_geometry_definition_t, mesh) == 0xB0);
static_assert(sizeof(instanced_geometry_definition_t) == 0xB8);

/*! structure_bsp_tag_resources, root of the sbsp's tag_resources */
struct structure_bsp_resources_t
{
    resource_block<coll::collision_bsp_t>           collision_bsps;
    resource_block<instanced_geometry_definition_t> instanced_geometry;
};

/*! Baked lighting stored per vertex, in a static_per_vertex buffer */
struct lightmap_per_vertex_t
{
    tag_block<std::array<u8, 0x20>> probes;
    be<i32>                         vertex_buffer;
};

static_assert(sizeof(lightmap_per_vertex_t) == 0x10);

/*! Where a cluster's or instance's light comes from; -1 for none */
struct lightmap_target_t
{
    be<i16> texture_array_index;
    be<i16> per_vertex;
};

struct lightmap_instance_t
{
    lightmap_target_t target;
    be<i16>           probe;
    u16               unknown_0;
};

static_assert(sizeof(lightmap_instance_t) == 0x8);

/*! Light at one point: dominant light, quadratic SH per colour channel */
struct lightmap_probe_t
{
    std::array<be<i16>, 4>  dominant_direction;
    std::array<be<i16>, 4>  dominant_intensity;
    std::array<be<i16>, 27> sh;
    u16                     unknown_0;
};

static_assert(sizeof(lightmap_probe_t) == 0x48);

/*!
 * \brief One BSP's baked lighting. Texels hold linear SH (4 coefficients)
 * plus the dominant light intensity, each as two DXT5 slices: the length
 * of the RGB vector is alpha0 * alpha1 * max_luminance, its direction
 * (rgb0 + rgb1) * 2 - 2. max_luminance per vector is in `compression`.
 */
struct lightmap_bsp_t
{
    be<u16>                          flags;
    be<i16>                          bsp; /*!< Into the scenario's structure BSPs */
    be<i32>                          checksum;
    std::array<be<Vecf3>, 18>        compression;
    tag_reference<>                    lightprobe_texture;
    tag_reference<>                    intensity_texture;
    tag_block<lightmap_per_vertex_t> per_vertex;
    tag_block<lightmap_target_t>     clusters;
    tag_block<lightmap_instance_t>   instances;
    tag_block<lightmap_probe_t>      probes;
    render_geometry_t                geometry;
};

static_assert(offsetof(lightmap_bsp_t, lightprobe_texture) == 0xE0);
static_assert(offsetof(lightmap_bsp_t, per_vertex) == 0x100);
static_assert(offsetof(lightmap_bsp_t, probes) == 0x124);
static_assert(offsetof(lightmap_bsp_t, geometry) == 0x130);
static_assert(sizeof(lightmap_bsp_t) == 0x1B4);

/*! scenario_lightmap ("sLdT"), one entry per BSP */
struct scenario_lightmap_t
{
    static constexpr tag_class_t tag_class = tag_class_t::sLdT;

    u32                       unknown_0;
    tag_block<lightmap_bsp_t> bsps;
};

static_assert(offsetof(scenario_lightmap_t, bsps) == 0x4);

struct scenario_bsp_t
{
    tag_reference<>         bsp;
    tag_reference<>         design;
    tag_reference<>         lighting;
    std::array<u8, 0x18>  unknown_0;
    tag_reference<>         cubemaps; /*!< One cube image per cubemap point */
    tag_reference<>         wind;
    u32                   unknown_1;
};

static_assert(offsetof(scenario_bsp_t, cubemaps) == 0x48);

static_assert(sizeof(scenario_bsp_t) == 0x6C);

/*! scenario ("scnr"): BSPs, scenery and where players start */
enum class atmosphere_flags_t : u16
{
    none                     = 0x0,
    enable_atmosphere        = 0x1,
    override_real_sun_values = 0x2,
    patchy_fog               = 0x4,
};
C_FLAGS(atmosphere_flags_t, u16);

/*!
 * \brief One atmosphere of a sky_atm_parameters ("skya") tag: the sun it
 * scatters (when overriding the real one), and Rayleigh/Mie scattering
 * with the coefficients already worked out (betas, theta prefixes).
 */
struct atmosphere_setting_t
{
    be<atmosphere_flags_t> flags;
    u16                    unknown_0;
    string_id              name;
    be<f32>                sun_pitch;   /*!< Degrees above the horizon */
    be<f32>                sun_heading; /*!< Degrees */
    be<Vecf3>              sun_color;
    be<f32>                sun_intensity;
    be<f32>                sea_level;
    be<f32>                rayleigh_height_scale;
    be<f32>                mie_height_scale;
    be<f32>                rayleigh_multiplier;
    be<f32>                mie_multiplier;
    be<f32>                sun_phase_function; /*!< Henyey-Greenstein g */
    be<f32>                desaturation;
    be<f32>                distance_bias;
    be<f32>                max_fog_thickness;
    be<Vecf3>              beta_m; /*!< Rayleigh */
    be<Vecf3>              beta_p; /*!< Mie */
    be<Vecf3>              beta_m_theta_prefix;
    be<Vecf3>              beta_p_theta_prefix;
    std::array<u8, 0x18>   patchy_fog;
    tag_reference<>          weather_effect;
    be<f32>                runtime_weight;
    be<f32>                runtime_effect_weight;
};

static_assert(offsetof(atmosphere_setting_t, beta_m) == 0x44);
static_assert(sizeof(atmosphere_setting_t) == 0xA4);

/*! sky_atm_parameters ("skya"): patchy fog sheets and the atmospheres */
struct sky_atmosphere_t
{
    static constexpr tag_class_t tag_class = tag_class_t::skya;

    be<u16>                         flags;
    u16                             unknown_0;
    tag_reference<>                   fog_bitmap;
    std::array<u8, 0x20>            fog_sheets;
    tag_block<atmosphere_setting_t> settings;
    tag_block<std::array<u8, 0x14>> underwater;
};

static_assert(offsetof(sky_atmosphere_t, settings) == 0x34);
static_assert(sizeof(sky_atmosphere_t) == 0x4C);

/*! A camera FX value the game blends towards */
template<typename T>
struct camera_fx_value_t
{
    be<u16> flags; /*!< 0x1: use the default */
    u16     unknown_0;
    be<T>   value;

    inline bool use_default() const
    {
        return flags.value() & 0x1;
    }
};

/*! camera_fx_settings ("cfxs"); exposures in stops */
struct camera_fx_settings_t
{
    static constexpr tag_class_t tag_class = tag_class_t::cfxs;

    be<u16>                    flags;
    u16                        unknown_0;
    be<f32>                    exposure; /*!< Target when auto exposure is off */
    be<f32>                    maximum_change;
    be<f32>                    blend_speed;
    bounds_f                   exposure_range;
    be<f32>                    auto_exposure_brightness;
    be<f32>                    auto_exposure_delay;
    camera_fx_value_t<f32>     auto_exposure_sensitivity;
    camera_fx_value_t<f32>     anti_bloom;
    camera_fx_value_t<f32>     bloom_point; /*!< Relative to the white point */
    be<f32>                    bloom_point_change[2];
    camera_fx_value_t<f32>     inherent_bloom;
    be<f32>                    inherent_bloom_change[2];
    camera_fx_value_t<f32>     bloom_intensity;
    be<f32>                    bloom_intensity_change[2];
    camera_fx_value_t<Vecf3>   bloom_large_color;
    camera_fx_value_t<Vecf3>   bloom_medium_color;
    camera_fx_value_t<Vecf3>   bloom_small_color;
};

static_assert(offsetof(camera_fx_settings_t, bloom_point) == 0x30);
static_assert(offsetof(camera_fx_settings_t, bloom_intensity) == 0x50);
static_assert(offsetof(camera_fx_settings_t, bloom_small_color) == 0x80);

enum class camera_fx_flags_t : u8
{
    none                     = 0x0,
    force_exposure           = 0x1,
    force_auto_exposure      = 0x2,
    override_exposure_bounds = 0x4,
    override_inherent_bloom  = 0x8,
    override_bloom_intensity = 0x10,
};
C_FLAGS(camera_fx_flags_t, u8);

/*! What a cluster's camera_fx index names: settings plus overrides */
struct camera_fx_palette_t
{
    string_id         name;
    tag_reference<>     settings; /*!< Empty: globals\default */
    camera_fx_flags_t flags;
    u8                unknown_0;
    u16               unknown_1;
    be<f32>           forced_exposure;
    be<f32>           forced_auto_exposure_brightness;
    bounds_f          exposure_range;
    be<f32>           inherent_bloom;
    be<f32>           bloom_intensity;
};

static_assert(sizeof(camera_fx_palette_t) == 0x30);

/*! The difficulties a squad's entry is placed on */
enum class squad_difficulty_flags_t : u16
{
    none      = 0x0,
    easy      = 0x1,
    normal    = 0x2,
    heroic    = 0x4,
    legendary = 0x8,
};
C_FLAGS(squad_difficulty_flags_t, u16);

enum class squad_starting_location_flags_t : u32
{
    none                             = 0x0,
    infection_form_explode           = 0x1,
    always_place                     = 0x4,
    initially_hidden                 = 0x8,
    vehicle_destroyed_when_no_driver = 0x10,
    vehicle_open                     = 0x20,
};
C_FLAGS(squad_starting_location_flags_t, u32);

enum class major_upgrade_t : u16
{
    normal,
    few,
    many,
    none,
    all,
};

enum class squad_grenade_t : u16
{
    none,
    human_grenade,
    covenant_plasma,
    brute_claymore,
    firebomb,
};

enum class squad_flags_t : u32
{
    none                          = 0x0,
    blind                         = 0x2,
    deaf                          = 0x4,
    braindead                     = 0x8,
    initially_placed              = 0x10,
    units_not_enterable_by_player = 0x20,
};
C_FLAGS(squad_flags_t, u32);

/*! A sky: scenery modelled around the level, and the BSPs it shows in */
/*! Where one actor of a squad starts; indices of -1 take the fire team's */
struct squad_starting_location_t
{
    be<squad_difficulty_flags_t> place_on;
    u16                   unknown_0;
    string_id             name;
    be<Vecf3>             position;
    be<i16>               reference_frame;
    be<i16>               bsp;
    be<Vecf2>             facing; /*!< Yaw, pitch; radians */
    be<f32>               roll;
    be<squad_starting_location_flags_t> flags;
    be<i16>               character; /*!< Into the character palette */
    be<i16>               weapon;    /*!< Into the weapon palette */
    be<i16>               secondary_weapon;
    u16                   unknown_1;
    be<i16>               vehicle; /*!< Into the vehicle palette: it starts in one */
    std::array<u8, 0x56>  unknown_2;
};

static_assert(offsetof(squad_starting_location_t, character) == 0x28);
static_assert(sizeof(squad_starting_location_t) == 0x88);

struct squad_fire_team_t
{
    be<squad_difficulty_flags_t>         place_on;
    u16                                  unknown_0;
    be<i16>                              normal_count;
    be<major_upgrade_t>                  major_upgrade;
    be<i16>                              character; /*!< Into the character palette */
    be<i16>                              weapon;    /*!< Into the weapon palette */
    be<i16>                              secondary_weapon;
    be<squad_grenade_t>                  grenade;
    std::array<u8, 0x38>                 unknown_1;
    tag_block<std::array<u8, 0x38>>      points;
    tag_block<squad_starting_location_t> starting_locations;
};

static_assert(offsetof(squad_fire_team_t, starting_locations) == 0x54);
static_assert(sizeof(squad_fire_team_t) == 0x60);

/*! A squad of actors, placed by the level's scripts (ai_place) */
struct squad_t
{
    std::array<char, 0x20>       name;
    be<squad_flags_t>            flags;
    be<i16>                      team;
    be<i16>                      parent_group;
    be<i16>                      initial_zone;
    be<i16>                      trigger;
    be<i16>                      initial_objective;
    be<i16>                      initial_task;
    tag_block<squad_fire_team_t> fire_teams;
    u32                          unknown_0;
};

static_assert(offsetof(squad_t, fire_teams) == 0x30);
static_assert(sizeof(squad_t) == 0x40);

struct scenario_sky_t
{
    tag_reference<> object;
    be<i16>       name;
    be<u16>       active_bsps; /*!< One bit per structure BSP, none = all */
};

static_assert(sizeof(scenario_sky_t) == 0x14);

/*! A zone set: which structure BSPs are loaded together */
struct zone_set_t
{
    string_id name;
    be<i32>   pvs;
    be<u32>   flags;
    be<u32>   bsps; /*!< One bit per structure BSP */
    be<u32>   required_designer_zones;
    be<u32>   forbidden_designer_zones;
    be<u32>   cinematic_zones;
    be<i32>   hint_previous;
    be<i32>   audibility;
};

static_assert(sizeof(zone_set_t) == 0x24);

/*! An oriented box: from position along forward, left and up by extents */
struct trigger_volume_t
{
    string_id name;
    be<i16>   object_name;
    be<i16>   node;
    string_id node_name;
    be<Vecf3> forward;
    be<Vecf3> up;
    be<Vecf3> position;
    be<Vecf3> extents;
    be<f32>   unknown_0;
    be<i16>   kill_trigger;
    be<i16>   editor_folder;

    /*! Whether `point` is inside */
    bool contains(Vecf3 const& point) const;
};

static_assert(sizeof(trigger_volume_t) == 0x44);

/*! A trigger volume that kills who enters it, or keeps them from dying outside */
struct volume_reference_t
{
    be<i16> trigger_volume;
};

static_assert(sizeof(volume_reference_t) == 0x2);

enum class zone_set_switch_flags_t : u16
{
    none              = 0x0,
    teleport_vehicles = 0x1,
};
C_FLAGS(zone_set_switch_flags_t, u16);

/*! Entering a trigger volume starts loading one zone set and switches to
 * another */
struct zone_set_switch_trigger_t
{
    be<zone_set_switch_flags_t> flags;
    be<i16> begin_zone_set;
    be<i16> trigger_volume;
    be<i16> commit_zone_set;
};

static_assert(sizeof(zone_set_switch_trigger_t) == 0x8);

/*! What a script expression evaluates to */
enum class script_value_type_t : u16
{
    unparsed,
    special_form,
    function_name,
    passthrough,
    void_,
    boolean,
    real,
    short_,
    long_,
    string,
    script,
    string_id,
    unit_seat_mapping,
    trigger_volume,
    cutscene_flag,
    cutscene_camera_point,
    cutscene_title,
    cutscene_recording,
    device_group,
    ai,
    ai_command_list,
    ai_command_script,
    ai_behavior,
    ai_orders,
    ai_line,
    starting_profile,
    conversation,
    zone_set,
    designer_zone,
    point_reference,
    style,
    object_list,
    folder,
    sound,
    effect,
    damage,
    looping_sound,
    animation_graph,
    damage_effect,
    object_definition,
    bitmap,
    shader,
    render_model,
    structure_definition,
    lightmap_definition,
    cinematic_definition,
    cinematic_scene_definition,
    bink_definition,
    any_tag,
    any_tag_not_resolving,
    game_difficulty,
    team,
    mp_team,
    controller,
    button_preset,
    joystick_preset,
    player_color,
    player_character_type,
    voice_output_setting,
    voice_mask,
    subtitle_setting,
    actor_type,
    model_state,
    event,
    character_physics,
    object,
    unit,
    vehicle,
    weapon,
    device,
    scenery,
    effect_scenery,
    object_name,
    unit_name,
    vehicle_name,
    weapon_name,
    device_name,
    scenery_name,
    effect_scenery_name,
    cinematic_lightprobe,
    animation_budget_reference,
    looping_sound_budget_reference,
    sound_budget_reference,
    invalid = 0xbaba,
};

enum class script_expression_flags_t : u16
{
    none               = 0x0,
    primitive          = 0x1,
    script_index       = 0x2,
    variable_index     = 0x4,
    parameter_variable = 0x10,
};
C_FLAGS(script_expression_flags_t, u16);

/*! A node of the level's scripts: a call, a value or a reference */
struct script_expression_t
{
    be<u16>              salt;
    be<u16>              opcode;
    be<script_value_type_t> value_type;
    be<script_expression_flags_t> flags;
    be<u32>              next;           /*!< Datum of the following sibling */
    be<u32>              string_address; /*!< Into the script strings */
    std::array<u8, 4>    data;           /*!< Most significant byte first */
    be<i16>              line;
    be<i16>              unknown_0;

    inline u32 data_u32() const
    {
        return (u32(data[0]) << 24) | (u32(data[1]) << 16) | (u32(data[2]) << 8) | u32(data[3]);
    }
};

static_assert(sizeof(script_expression_t) == 0x18);

enum class script_type_t : u16
{
    startup,
    dormant,
    continuous,
    static_,
    command_script,
    stub,
};

struct script_parameter_t
{
    std::array<char, 0x20>  name;
    be<script_value_type_t> type;
    u16                     unknown_0;
};

static_assert(sizeof(script_parameter_t) == 0x24);

struct script_t
{
    std::array<char, 0x20>        name;
    be<script_type_t>             type;
    be<script_value_type_t>       return_type;
    be<u32>                       root; /*!< Datum of its expression */
    tag_block<script_parameter_t> parameters;
};

static_assert(sizeof(script_t) == 0x34);

struct script_global_t
{
    std::array<char, 0x20>  name;
    be<script_value_type_t> type;
    u16                     unknown_0;
    be<u32>                 initializer; /*!< Datum of its expression */
};

static_assert(sizeof(script_global_t) == 0x28);

/*! A named spot the scripts refer to */
struct cutscene_flag_t
{
    u32       unknown_0;
    string_id name;
    be<Vecf3> position;
    be<Vecf2> facing; /*!< Yaw, pitch; radians */
};

static_assert(sizeof(cutscene_flag_t) == 0x1C);

struct squad_group_t
{
    std::array<char, 0x20> name;
    be<i16>                parent; /*!< Another group, < 0 = none */
    i16                    unknown_0;
    be<i16>                initial_objective;
    i16                    unknown_1;
};

static_assert(sizeof(squad_group_t) == 0x28);

/*! What squads are after, in tasks they are handed out to */
struct ai_objective_t
{
    string_id                       name;
    be<i16>                         zone;
    be<i16>                         first_task;
    tag_block<std::array<u8, 0xCC>> tasks;
};

static_assert(sizeof(ai_objective_t) == 0x14);

struct scenario_t
{
    static constexpr tag_class_t tag_class = tag_class_t::scnr;

    std::array<u8, 0x14>             unknown_0;
    tag_block<scenario_bsp_t>        bsps;
    tag_reference<>                    structure_seams;
    tag_block<scenario_sky_t>        skies;
    tag_block<std::array<u8, 0x2C>>  zone_set_pvs;
    tag_block<std::array<u8, 0x64>>  zone_set_audibility;
    tag_block<zone_set_t>            zone_sets;
    tag_block<std::array<u8, 0xC>>   lighting_zone_sets;
    std::array<u8, 0x50>             unknown_1;
    tag_block<scenery_placement_t>   scenery;
    tag_block<palette_entry_t>       scenery_palette;
    tag_block<biped_placement_t>     bipeds;
    tag_block<palette_entry_t>       biped_palette;
    tag_block<vehicle_placement_t>   vehicles;
    tag_block<palette_entry_t>       vehicle_palette;
    tag_block<equipment_placement_t> equipment;
    tag_block<palette_entry_t>       equipment_palette;
    tag_block<weapon_placement_t>    weapons;
    tag_block<palette_entry_t>       weapon_palette;
    std::array<u8, 0xC>              unknown_5;
    tag_block<machine_placement_t>   machines;
    tag_block<palette_entry_t>       machine_palette;
    std::array<u8, 0x30>             unknown_6;
    tag_block<sound_scenery_placement_t> sound_scenery;
    tag_block<palette_entry_t>           sound_scenery_palette;
    std::array<u8, 0xA8>             unknown_9;
    tag_block<starting_profile_t>    starting_profiles;
    tag_block<starting_location_t>   starting_locations;
    tag_block<trigger_volume_t>      trigger_volumes;
    std::array<u8, 0xC>              unknown_8;
    tag_block<zone_set_switch_trigger_t> zone_set_switch_triggers;
    std::array<u8, 0xFC>             unknown_3;
    tag_block<squad_group_t>         squad_groups;
    tag_block<squad_t>               squads;
    std::array<u8, 0x18>             unknown_10;
    tag_block<tag_reference<>>       character_palette; /*!< char */
    std::array<u8, 0x24>             unknown_11;
    data_reference                   script_strings;
    tag_block<script_t>              scripts;
    tag_block<script_global_t>       globals;
    std::array<u8, 0x24>             unknown_12;
    tag_block<cutscene_flag_t>       cutscene_flags;
    std::array<u8, 0x50>             unknown_14;
    tag_block<volume_reference_t>    kill_triggers;
    tag_block<volume_reference_t>    safe_zones;
    tag_block<script_expression_t>   script_expressions;
    std::array<u8, 0x54>             unknown_13;
    tag_block<camera_fx_palette_t>   camera_fx;
    std::array<u8, 0xD8>             unknown_4;
    tag_block<crate_placement_t>     crates;
    tag_block<palette_entry_t>       crate_palette;
    std::array<u8, 0xB0>             unknown_7;
    tag_reference<>                    camera_effects; /*!< cfxs where no cluster names one */
    std::array<u8, 0x5C>             unknown_15;
    tag_block<ai_objective_t>        ai_objectives;
};

static_assert(offsetof(scenario_t, bsps) == 0x14);
static_assert(offsetof(scenario_t, skies) == 0x30);
static_assert(offsetof(scenario_t, scenery) == 0xBC);
static_assert(offsetof(scenario_t, scenery_palette) == 0xC8);
static_assert(offsetof(scenario_t, bipeds) == 0xD4);
static_assert(offsetof(scenario_t, sound_scenery) == 0x188);
static_assert(offsetof(scenario_t, vehicles) == 0xEC);
static_assert(offsetof(scenario_t, weapons) == 0x11C);
static_assert(offsetof(scenario_t, machines) == 0x140);
static_assert(offsetof(scenario_t, zone_sets) == 0x54);
static_assert(offsetof(scenario_t, starting_profiles) == 0x248);
static_assert(offsetof(scenario_t, starting_locations) == 0x254);
static_assert(offsetof(scenario_t, trigger_volumes) == 0x260);
static_assert(offsetof(scenario_t, zone_set_switch_triggers) == 0x278);
static_assert(offsetof(scenario_t, crates) == 0x5E8);
static_assert(offsetof(scenario_t, squad_groups) == 0x380);
static_assert(offsetof(scenario_t, squads) == 0x38C);
static_assert(offsetof(scenario_t, scripts) == 0x3F4);
static_assert(offsetof(scenario_t, cutscene_flags) == 0x430);
static_assert(offsetof(scenario_t, character_palette) == 0x3B0);
static_assert(offsetof(scenario_t, script_strings) == 0x3E0);
static_assert(offsetof(scenario_t, kill_triggers) == 0x48C);
static_assert(offsetof(scenario_t, script_expressions) == 0x4A4);
static_assert(offsetof(scenario_t, camera_fx) == 0x504);
static_assert(offsetof(scenario_t, camera_effects) == 0x6B0);
static_assert(offsetof(scenario_t, ai_objectives) == 0x71C);

} // namespace blam::elegy
