#include "game/forge_controller.h"

#include "caching/caching.h"
#include "loading/blam_files.h"
#include "physics.h"
#include "components.h"
#include "animation/animation.h"
#include "crunched/loading_screen.h"
#include "data.h"
#include "network/networking.h"
#include "render/rendering.h"
#include "selected_version.h"
#include "ui/ui.h"
#include "ui/ui_profile.h"

#include <coffee/components/restricted_subsystem.h>
#include <coffee/core/types/input/keymap_latin1.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>

using ForgeControllerManifest = compo::SubsystemManifest<
    type_list_t<
        Model,
        const AnimationPlayback,
        const NetworkInfo,
        const PhysicsData,
        const PlayerCamera,
        const PlayerInfo,
        const PlayerInput
    >,
    type_list_t<
        gfx::system,
        PostProcessParameters,
        ScreenClear,
        ScreenText,
        GameEventBus,
        PhysicsBus,
        BlamFiles<halo_version>,
        ModelCache<halo_version>,
        const LoadingStatus,
        const NetworkState
    >,
    type_list_t<
        comp_app::ControllerInput,
        comp_app::EventBus<SoundEvent>,
        comp_app::GraphicsFramebuffer
    >
>;

struct ForgeController : compo::RestrictedSubsystem<ForgeController, ForgeControllerManifest>
{
    using type = ForgeController;
    using Proxy = compo::proxy_of<ForgeControllerManifest>;

    void start_restricted(Proxy& p, compo::time_point const& t)
    {
        if(!forge_cursor)
        {
            load_resources(p.subsystem<gfx::system>());
        }
        if(m_spawn_queue)
            m_spawn_queue->poll();
        if(auto const generation = p.subsystem<BlamFiles<halo_version>>().load_generation;
           std::exchange(m_forged_generation, generation) != generation)
        {
            m_forged.clear();
            m_poses.clear();
            m_unposed.clear();
        }
        for(auto const& [net_id, respawns] : std::exchange(m_spawned, {}))
            m_forged[net_id] = respawns;
        pose_placed(p);
        f32 const dt = m_last_time == compo::time_point{} ? 0.f : std::chrono::duration<f32>(t - m_last_time).count();
        m_last_time  = t;

        PostProcessParameters* postproc;
        p.subsystem(postproc);

        auto* framebuffer = p.service<comp_app::GraphicsFramebuffer>();
        comp_app::EventBus<SoundEvent>* sound_bus = p.service<comp_app::EventBus<SoundEvent>>();

        auto fb_size = framebuffer->size();

        auto& extra_quads = p.subsystem<ScreenClear>().extra_quads;

        // Set up forge cursors
        u32 num_players{0};
        for(auto const& player : p.select<PlayerInfo, PlayerCamera>())
        {
            auto [info, camera] = player.components();
            if(!camera.is_active())
                continue;
            num_players++;
        }
        auto screen_bounds = [&](PlayerInfo const& info) -> Vecf4 {
            switch(num_players)
            {
            case 2:
                return Vecf4(
                    0,
                    (fb_size.h / 2) * (1 - info.seat_idx),
                    fb_size.w,
                    fb_size.h / 2);
            case 3:
            case 4:
            {
                auto x = info.seat_idx % 2;
                auto y = 1 - info.seat_idx / 2;
                return Vecf4(
                    (fb_size.w / 2) * x,
                    (fb_size.h / 2) * y,
                    fb_size.w / 2,
                    fb_size.h / 2);
            }
            default:
                return Vecf4(0, 0, fb_size.w, fb_size.h);
            }
        };
        auto* controllers = p.service<comp_app::ControllerInput>();
        for(auto const& player : p.select<PlayerInfo, PlayerInput, PlayerCamera>())
        {
            auto [info, input, camera] = player.components();
            /* Tracked while hidden too, so a button still held as a menu
             * closes does not count as pressed */
            auto& buttons = m_buttons[player.id()];
            sample_buttons(buttons, input, camera, controllers);
            /* Held, left and right run on through a biped's values */
            buttons.again_left  = buttons.left.repeats(buttons.held_left, dt);
            buttons.again_right = buttons.right.repeats(buttons.held_right, dt);
            /* Only in game: this player's open menu owns the buttons */
            if(info.mode.physics ||
                    !camera.is_active() ||
                    !postproc->forge_overlay ||
                    input.input_mode != PlayerInput::input_mode_t::game)
            {
                buttons.frame_end();
                continue;
            }

            auto bounds = screen_bounds(info);
            f32 aspect = bounds.z / bounds.w;
            auto size = Vecf2{bounds.z * 0.1f / aspect, bounds.w * 0.1f};
            /* Green while carrying something, cyan when idle */
            auto const* physics = p.get<PhysicsData>(player.id());
            bool const  holding = physics && physics->grabbed != 0;
            // Forge cursor
            extra_quads.push_back({
                .position = Vecf2{bounds.x, bounds.y} +
                            Vecf2{bounds.z / 2 - size.x / 2, bounds.w / 2 + size.y / 2},
                .size     = Vecf2{size.x, -size.y},
                .atlas_offset = Vecf2{0.f, 0.5f},
                .atlas_scale = Vecf2{0.5f, 0.5f},
                .tint     = holding ? Vecf4{0.1f, 1.5f, 0.15f, 0.9f}
                                    : Vecf4{0.15f, 1.1f, 1.5f, 0.8f},
                .sampler  = forge_cursor_smp,
            });
            draw_menu(p, player.id(), buttons, camera, bounds, fb_size.h);
            draw_legend(p, camera, bounds, fb_size.h);
            draw_flags(p, player.id(), camera, bounds);
            if(holding)
                draw_help(p, bounds, fb_size.h);
            buttons.frame_end();
        }
    }

    // Object picker
    static constexpr u32 box_size = 480;
    static constexpr u32 box_width = 300;
    static constexpr u32 element_size = 40;
    static constexpr u32 padding = 4;
    static constexpr u32 element_spacing = element_size + padding;
    static constexpr u32 box_margin = 10;
    static constexpr u32 screen_margin = 10;
    static constexpr u32 icon_size = 36;
    /* Rows below the header */
    static constexpr u32 visible_rows =
        (box_size - box_margin * 2) / element_spacing - 1;
    static constexpr f32 spawn_distance = 3.f;

    struct entry_t
    {
        blam::tag_t const* tag;
        std::u16string     label;
    };

    struct group_t
    {
        blam::tag_class_t    tag_class;
        std::u16string       title;
        std::vector<entry_t> entries;
    };

    struct buttons_t
    {
        debounced_button_t up{};
        debounced_button_t down{};
        debounced_button_t left{};
        debounced_button_t right{};
        debounced_button_t accept{};
        debounced_button_t cancel{};
        f32                held_left{0.f}, held_right{0.f}; /*!< s */
        bool               again_left{false}, again_right{false};

        void frame_end()
        {
            up.frame_end();
            down.frame_end();
            left.frame_end();
            right.frame_end();
            accept.frame_end();
            cancel.frame_end();
        }
    };

    /* D-pad, A and B, or arrows, enter and backspace */
    static void sample_buttons(
        buttons_t&                             buttons,
        PlayerInput const&                     input,
        PlayerCamera const&                    camera,
        comp_app::interfaces::ControllerInput* controllers)
    {
        using namespace Coffee::Input;
        if(controllers && camera.controller.index)
        {
            auto const& b = controllers->state(*camera.controller.index).buttons.e;
            /* LB + d-pad turns what is carried */
            buttons.up     |= b.p_up && !b.b_l;
            buttons.down   |= b.p_down && !b.b_l;
            buttons.left   |= b.p_left && !b.b_l;
            buttons.right  |= b.p_right && !b.b_l;
            buttons.accept |= b.a;
            buttons.cancel |= b.b;
        }
        if(camera.keyboard.enabled)
        {
            auto key = [&input](u16 k) {
                return StandardCamera::has_key(input.keys, k);
            };
            buttons.up     |= key(CK_Up);
            buttons.down   |= key(CK_Down);
            buttons.left   |= key(CK_Left);
            buttons.right  |= key(CK_Right);
            buttons.accept |= key(CK_EnterCR) || key(CK_EnterNL) || key(CK_KP_Enter);
            buttons.cancel |= key(CK_BackSpace);
        }
    }

    /* The top level lists the sections; in Objects, group < 0 lists the
     * groups */
    enum class section_t : i32
    {
        top = -1,
        objects,
        spawns, /*!< Weapons that come back once taken */
        flags,  /*!< The map's netgame flags, picked up and put down */
        layout, /*!< What was placed, kept on disk per map */
        bipeds, /*!< The colours, variant and pose of the biped aimed at */
    };
    static constexpr std::array<std::u16string_view, 5> section_titles = {u"Objects", u"Spawns", u"Flags", u"Layout", u"Bipeds"};
    static constexpr std::array<std::u16string_view, 2> layout_rows    = {u"Save layout", u"Load layout"};

    struct menu_t
    {
        section_t section{section_t::top};
        i32       group{-1};
        u32       row{0};
        u32       scroll{0};
        u64       biped{0}; /*!< Last one aimed at */
        std::vector<u32> colors; /*!< The change colours its shaders show, A = 0 */
        blam::antr::header const* graph{nullptr};
        std::vector<u32> poses; /*!< The graph's whole-body animations */
    };

    static std::u16string widen(std::string_view text)
    {
        return {text.begin(), text.end()};
    }

    /* Object tag classes in menu order, the rest by their class code */
    static std::pair<u32, std::u16string> class_title(blam::tag_class_t cls)
    {
        using blam::tag_class_t;
        constexpr std::array<std::pair<tag_class_t, std::string_view>, 11>
            titles = {{
                {tag_class_t::vehi, "Vehicles"},
                {tag_class_t::weap, "Weapons"},
                {tag_class_t::eqip, "Equipment"},
                {tag_class_t::scen, "Scenery"},
                {tag_class_t::bipd, "Bipeds"},
                {tag_class_t::mach, "Machines"},
                {tag_class_t::ctrl, "Controls"},
                {tag_class_t::lifi, "Light fixtures"},
                {tag_class_t::garb, "Garbage"},
                {tag_class_t::proj, "Projectiles"},
                {tag_class_t::ssce, "Sound scenery"},
            }};
        for(u32 i = 0; i < titles.size(); i++)
            if(titles[i].first == cls)
                return {i, widen(titles[i].second)};
        auto const     v = static_cast<u32>(cls);
        std::u16string code;
        for(auto shift : {24, 16, 8, 0})
            if(char c = static_cast<char>((v >> shift) & 0xFF))
                code.push_back(static_cast<char16_t>(c));
        return {static_cast<u32>(titles.size()), code};
    }

    /* Spawnable object tags of the loaded map, grouped by class. The
     * generation moves as a load starts: wait for the map itself */
    void refresh_catalog(BlamFiles<halo_version> const& files, LoadingStatus const& loading)
    {
        if(files.load_generation == m_catalog_generation)
            return;
        if(loading.loaded_map != LoadingStatus::loaded)
        {
            m_groups.clear();
            m_menus.clear();
            return;
        }
        m_catalog_generation = files.load_generation;
        m_groups.clear();
        m_menus.clear();

        blam::tag_index_view<halo_version> index(files.container);
        for(auto const& tag : index)
        {
            if(!tag.valid() || !tag.matches(blam::tag_class_t::obje))
                continue;
            auto group = std::find_if(
                m_groups.begin(), m_groups.end(), [&tag](group_t const& g) {
                    return g.tag_class == tag.tag_class();
                });
            if(group == m_groups.end())
            {
                m_groups.push_back({
                    .tag_class = tag.tag_class(),
                    .title     = class_title(tag.tag_class()).second,
                });
                group = std::prev(m_groups.end());
            }
            /* The last path part names it; the folder tells twins apart */
            std::string_view path   = index.name_of(tag);
            auto const       cut    = path.rfind('\\');
            std::string_view name   = path.substr(cut + 1);
            std::string_view folder = cut == std::string_view::npos
                                          ? std::string_view{}
                                          : path.substr(0, cut);
            folder = folder.substr(folder.rfind('\\') + 1);
            group->entries.push_back({&tag, widen(name)});
            m_folders[&tag] = widen(folder);
        }
        for(auto& group : m_groups)
        {
            std::sort(
                group.entries.begin(),
                group.entries.end(),
                [](entry_t const& a, entry_t const& b) {
                    return a.label < b.label;
                });
            for(size_t i = 0; i < group.entries.size(); i++)
            {
                bool const twin =
                    (i > 0 &&
                     group.entries[i - 1].label == group.entries[i].label) ||
                    (i + 1 < group.entries.size() &&
                     group.entries[i + 1].label == group.entries[i].label);
                if(twin)
                    group.entries[i].label +=
                        u" (" + m_folders[group.entries[i].tag] + u")";
            }
        }
        std::sort(
            m_groups.begin(), m_groups.end(), [](group_t const& a, group_t const& b) {
                auto const [ia, ta] = class_title(a.tag_class);
                auto const [ib, tb] = class_title(b.tag_class);
                return ia != ib ? ia < ib : ta < tb;
            });
        m_folders.clear();
    }

    u32 rows_of(menu_t const& menu) const
    {
        if(menu.section == section_t::top)
            return static_cast<u32>(section_titles.size());
        if(menu.section == section_t::spawns)
        {
            auto const* weapons = weapon_group();
            return weapons ? static_cast<u32>(weapons->entries.size()) : 0u;
        }
        if(menu.section == section_t::flags)
            return static_cast<u32>(m_flag_rows.size());
        if(menu.section == section_t::layout)
            return static_cast<u32>(layout_rows.size());
        if(menu.section == section_t::bipeds)
            return menu.biped ? static_cast<u32>(menu.colors.size()) + (menu.poses.empty() ? 1 : 3) : 0u; /* The variant, then pose and frame */
        if(menu.group < 0)
            return static_cast<u32>(m_groups.size());
        return static_cast<u32>(m_groups[menu.group].entries.size());
    }

    void navigate(
        Proxy& p, u64 player, menu_t& menu, buttons_t const& pressed, PlayerCamera const& camera, bool may_spawn)
    {
        u32 const rows = rows_of(menu);
        if(pressed.up && menu.row > 0)
            menu.row--;
        if(pressed.down && menu.row + 1 < rows)
            menu.row++;
        bool const enter = (pressed.right || pressed.accept) && rows;
        bool const back  = pressed.left || pressed.cancel;
        if(menu.section == section_t::top)
        {
            if(enter)
                menu = {.section = static_cast<section_t>(menu.row)};
        } else if(menu.section == section_t::spawns)
        {
            if(back)
                menu = {.row = static_cast<u32>(menu.section)};
            else if(pressed.accept && rows && may_spawn)
                spawn(p, weapon_group()->entries[menu.row], camera, true);
        } else if(menu.section == section_t::layout)
        {
            if(back)
                menu = {.row = static_cast<u32>(menu.section)};
            else if(pressed.accept && may_spawn)
                menu.row == 0 ? save_layout(p) : load_layout(p);
        } else if(menu.section == section_t::bipeds)
        {
            if(pressed.cancel || (pressed.left && !rows))
                menu = {.row = static_cast<u32>(menu.section)};
            else if(bool const less = pressed.left || pressed.again_left;
                    rows && may_spawn && (less || pressed.right || pressed.again_right || pressed.accept))
                modify(p, menu, less ? -1 : 1);
        } else if(menu.section == section_t::flags)
        {
            /* A picks the flag up, and A again puts it where it is shown */
            auto carried = m_carried.find(player);
            if(carried != m_carried.end())
            {
                if(pressed.accept)
                    put_down(p, carried->second, camera);
                if(pressed.accept || pressed.cancel)
                    m_carried.erase(carried);
            } else if(back)
                menu = {.row = static_cast<u32>(menu.section)};
            else if(pressed.accept && rows && may_spawn)
                m_carried[player] = m_flag_rows[menu.row];
        } else if(menu.group < 0)
        {
            if(enter)
                menu = {.section = menu.section, .group = static_cast<i32>(menu.row)};
            else if(back)
                menu = {.row = static_cast<u32>(menu.section)};
        } else if(back)
            menu = {.section = menu.section, .row = static_cast<u32>(menu.group)};
        else if(pressed.accept && rows && may_spawn)
            spawn(p, m_groups[menu.group].entries[menu.row], camera);
        if(menu.row < menu.scroll)
            menu.scroll = menu.row;
        if(menu.row >= menu.scroll + visible_rows)
            menu.scroll = menu.row + 1 - visible_rows;
    }

    /* In front of the camera, facing its way; a client asks the server */
    group_t const* weapon_group() const
    {
        auto it = std::find_if(m_groups.begin(), m_groups.end(), [](group_t const& g) {
            return g.tag_class == blam::tag_class_t::weap;
        });
        return it == m_groups.end() ? nullptr : &*it;
    }

    void spawn(Proxy& p, entry_t const& entry, PlayerCamera const& camera, bool respawns = false)
    {
        auto const& net    = p.subsystem<NetworkState>();
        bool const  client = !net.clock_authority &&
                            net.client_state != NetworkState::ClientState::None;
        Vecf3 const forward =
            glm::transpose(Matf3(camera.rotation)) * Vecf3{0.f, 0.f, -1.f};
        Quatf rotation = glm::angleAxis(
            std::atan2(forward.y, forward.x), Vecf3{0.f, 0.f, 1.f});
        /* Projectiles fly where the camera looks, pitch included */
        if(entry.tag->matches(blam::tag_class_t::proj))
            rotation *= glm::angleAxis(
                -std::asin(std::clamp(forward.z, -1.f, 1.f)),
                Vecf3{0.f, 1.f, 0.f});
        SpawnObjectEvent spawn{
            .object       = entry.tag->as_ref(),
            .position     = camera.camera.position + forward * spawn_distance,
            .rotation     = rotation,
            .server_owned = client,
            .announce     = true,
            .respawns     = respawns,
            .forged       = true,
        };
        GameEvent ev{.type = GameEvent::SpawnObject};
        p.subsystem<GameEventBus>().inject(ev, &spawn);
    }

    /* ---- Bipeds ---- */

    static blam::scn::unit const* unit_of(Proxy& p, u64 id)
    {
        auto const* model = p.template get<Model>(id);
        if(!model || !model->origin_object || !model->origin_object->matches(blam::tag_class_t::bipd))
            return nullptr;
        auto unit = model->origin_object->template data<blam::scn::unit>(
            p.subsystem<BlamFiles<halo_version>>().container.magic);
        return unit.has_value() ? unit.value() : nullptr;
    }

    /* The biped under the cursor, or still the last one that was */
    void aim_biped(Proxy& p, u64 player, menu_t& menu, PlayerCamera const& camera)
    {
        Vecf3 const forward = glm::transpose(Matf3(camera.rotation)) * Vecf3{0.f, 0.f, -1.f};
        Physics::Event   ev{Physics::Event::Raycast};
        Physics::Raycast ray{
            .from   = camera.camera.position,
            .to     = camera.camera.position + forward * flag_reach,
            .ignore = player,
        };
        p.subsystem<PhysicsBus>().process(ev, &ray);
        if(ray.hit && unit_of(p, ray.entity_id))
            menu.biped = ray.entity_id;
        auto const* unit = unit_of(p, menu.biped);
        if(!unit)
            menu.biped = 0;
        menu.colors = unit ? colors_of(p, *unit) : std::vector<u32>{};
        auto const* anim  = unit ? p.template get<AnimationPlayback>(menu.biped) : nullptr;
        auto const* graph = anim ? anim->graph : nullptr;
        if(std::exchange(menu.graph, graph) != graph)
            menu.poses = poses_of(p, graph);
        menu.row = std::min(menu.row, std::max(rows_of(menu), 1u) - 1);
    }

    static auto clips_of(Proxy& p, blam::antr::header const* graph)
    {
        return graph->animations.data(p.subsystem<BlamFiles<halo_version>>().container.magic);
    }

    /* Cutscenes' place the body in the world, and would carry it off */
    static std::vector<u32> poses_of(Proxy& p, blam::antr::header const* graph)
    {
        std::vector<u32> out;
        if(!graph)
            return out;
        if(auto clips = clips_of(p, graph); clips.has_value())
            for(u32 i = 0; i < clips.value().size(); i++)
                if(auto const& clip = clips.value()[i];
                   clip.type == blam::antr::anim_type::base && clip.frame_count > 0 && !clip.is_world_relative())
                    out.push_back(i);
        return out;
    }

    /* Which animation a biped was posed in, and the frame it holds */
    struct pose_t
    {
        i32 animation{-1};
        i32 frame{-1}; /*!< -1 plays it, over and over */
    };

    pose_t pose_of(u64 id) const
    {
        auto it = m_poses.find(id);
        return it != m_poses.end() ? it->second : pose_t{};
    }

    void set_pose(Proxy& p, u64 id, blam::antr::header const* graph, pose_t pose)
    {
        PlayModelAnimationEvent play{.entity = id, .animation = pose.animation, .loop = true, .fade = 0.f};
        if(pose.animation < 0)
            m_poses.erase(id);
        else
        {
            auto clips = clips_of(p, graph);
            if(!clips.has_value() || static_cast<size_t>(pose.animation) >= clips.value().size())
                return;
            auto const& clip = clips.value()[pose.animation];
            if(pose.frame >= 0)
            {
                play.time = static_cast<f32>(pose.frame) / clip.frame_rate();
                play.rate = 0.f;
            }
            m_poses[id] = pose;
        }
        GameEvent ev{.type = GameEvent::PlayModelAnimation};
        p.subsystem<GameEventBus>().inject(ev, &play);
    }

    /* Poses from a layout, once their bipeds have an animation graph */
    void pose_placed(Proxy& p)
    {
        if(m_unposed.empty())
            return;
        for(auto object : p.select<NetworkInfo, AnimationPlayback>())
            if(auto it = m_unposed.find(object.get<NetworkInfo>().instance_id); it != m_unposed.end())
                if(auto const* graph = object.get<AnimationPlayback>().graph)
                {
                    set_pose(p, object.id(), graph, it->second);
                    m_unposed.erase(it);
                }
    }

    std::vector<u32> colors_of(Proxy& p, blam::scn::unit const& unit)
    {
        using blam::shader::shader_model;
        auto const&      container = p.subsystem<BlamFiles<halo_version>>().container;
        auto const*      mod2      = p.subsystem<ModelCache<halo_version>>().get_header(unit.model);
        std::vector<u32> out;
        if(!mod2)
            return out;
        blam::tag_index_view<halo_version> index(container);
        if(auto shaders = mod2->shaders.data(container.magic); shaders.has_value())
            for(auto const& shader : shaders.value())
            {
                auto const tag = index.find(shader.ref);
                if(tag == index.end() || !(*tag).matches(blam::tag_class_t::soso))
                    continue;
                auto info = (*tag).template data<shader_model>(container.magic);
                if(!info.has_value() || info.value()->change_color_src == shader_model::change_color_t::none)
                    continue;
                u32 const color = static_cast<u32>(info.value()->change_color_src) - 1;
                if(color < 4 && std::find(out.begin(), out.end(), color) == out.end())
                    out.push_back(color);
            }
        std::sort(out.begin(), out.end());
        return out;
    }

    /* Which of its models' looks it wears, and how many there are: damaged
     * and blurred ones aside */
    std::pair<u32, u32> variant_of(Proxy& p, u64 id)
    {
        auto const* unit  = unit_of(p, id);
        auto const* model = p.template get<Model>(id);
        auto const& magic = p.subsystem<BlamFiles<halo_version>>().container.magic;
        auto const* mod2  = unit ? p.subsystem<ModelCache<halo_version>>().get_header(unit->model) : nullptr;
        std::pair<u32, u32> out{0, 1};
        if(!mod2)
            return out;
        if(auto regions = mod2->regions.data(magic); regions.has_value())
            for(u32 r = 0; r < regions.value().size() && r < 8; r++)
                if(u32 const looks = looks_of(regions.value()[r], magic); looks > out.second)
                    out = {(model->permutations >> (4 * r)) & 0xFu, looks};
        return out;
    }

    template<typename Region>
    static u32 looks_of(Region const& region, blam::map_ptr const& magic)
    {
        auto perms = region.permutations.data(magic);
        u32  n     = 0;
        while(perms.has_value() && n < perms.value().size() && n < 16 && !perms.value()[n].name.str().starts_with('~'))
            n++;
        return n;
    }

    /* The selected row's next value, or the one before */
    void modify(Proxy& p, menu_t const& menu, i32 way)
    {
        auto* model = p.template get<Model>(menu.biped);
        if(!model)
            return;
        if(menu.row < menu.colors.size())
        {
            /* Past either end it has its tag's own again */
            auto const& palette = PlayerProfile::colors;
            i32 const   count   = static_cast<i32>(palette.size()) + 1;
            u32&        color   = model->change_colors[menu.colors[menu.row]];
            i32 const   next    = (color_index(color) + way + count) % count;
            color               = next ? pack_color(palette[next - 1].rgb) : 0u;
            return;
        }
        if(menu.row > menu.colors.size())
        {
            pose_t pose = pose_of(menu.biped);
            if(menu.row == menu.colors.size() + 1)
            {
                /* Past either end it moves by itself again */
                auto const at    = std::ranges::find(menu.poses, static_cast<u32>(pose.animation));
                i32 const  count = static_cast<i32>(menu.poses.size()) + 1;
                i32 const  now   = at == menu.poses.end() ? 0 : static_cast<i32>(at - menu.poses.begin()) + 1;
                i32 const  next  = (now + way + count) % count;
                pose.animation   = next ? static_cast<i32>(menu.poses[next - 1]) : -1;
                pose.frame       = std::min(pose.frame, 0);
            } else if(pose.animation < 0)
                return;
            else if(auto clips = clips_of(p, menu.graph); clips.has_value())
            {
                i32 const count = clips.value()[pose.animation].frame_count + 1;
                pose.frame      = (pose.frame + 1 + way + count) % count - 1;
            }
            set_pose(p, menu.biped, menu.graph, pose);
            return;
        }
        auto const [now, looks] = variant_of(p, menu.biped);
        u32 const   next        = (now + looks + static_cast<u32>(way)) % looks;
        auto const& magic       = p.subsystem<BlamFiles<halo_version>>().container.magic;
        auto const* mod2        = p.subsystem<ModelCache<halo_version>>().get_header(unit_of(p, menu.biped)->model);
        SetPermutationEvent change{.object = menu.biped, .all = model->permutations};
        if(auto regions = mod2 ? mod2->regions.data(magic) : decltype(mod2->regions.data(magic)){}; regions.has_value())
            for(u32 r = 0; r < regions.value().size() && r < 8; r++)
                if(next < looks_of(regions.value()[r], magic))
                    change.all = (*change.all & ~(0xFu << (4 * r))) | (next << (4 * r));
        GameEvent ev{.type = GameEvent::SetPermutation};
        p.subsystem<GameEventBus>().inject(ev, &change);
    }

    /* Into the armour colours, from 1; 0 is its tag's own */
    static i32 color_index(u32 color)
    {
        auto const& palette = PlayerProfile::colors;
        for(size_t i = 0; color && i < palette.size(); i++)
            if(pack_color(palette[i].rgb) == color)
                return static_cast<i32>(i) + 1;
        return 0;
    }

    std::u16string biped_label(Proxy& p, menu_t const& menu, u32 row)
    {
        auto const* model = p.template get<Model>(menu.biped);
        if(!model)
            return {};
        if(row < menu.colors.size())
        {
            u32 const own   = model->change_colors[menu.colors[row]];
            i32 const color = color_index(own);
            return std::u16string(u"Colour ") + static_cast<char16_t>(u'A' + menu.colors[row]) + u": " +
                   (color ? PlayerProfile::colors[color - 1].name : own ? u"Custom" : u"Default");
        }
        if(row > menu.colors.size())
        {
            pose_t const pose  = pose_of(menu.biped);
            bool const   named = row == menu.colors.size() + 1;
            auto         clips = clips_of(p, menu.graph);
            if(pose.animation < 0 || !clips.has_value() || static_cast<size_t>(pose.animation) >= clips.value().size())
                return named ? u"Pose: Default" : u"Frame: -";
            auto const& clip = clips.value()[pose.animation];
            if(named)
                return widen(clip.name.str()); /* Alone, they are long */
            return pose.frame < 0 ? std::u16string(u"Frame: Playing")
                                  : u"Frame: " + widen(std::to_string(pose.frame + 1)) + u"/" +
                                        widen(std::to_string(static_cast<i32>(clip.frame_count)));
        }
        auto const [now, looks] = variant_of(p, menu.biped);
        return u"Variant " + widen(std::to_string(now + 1)) + u"/" + widen(std::to_string(looks));
    }

    /* ---- Layouts ---- */

    static Coffee::Resource layout_file(BlamFiles<halo_version> const& files)
    {
        return Coffee::Resource(
            fmt::format("forge/{}.json", files.container.internal_name()), Coffee::RSCA::ConfigFile);
    }

    /* Forged objects as they stand, and where the flags lie */
    void save_layout(Proxy& p)
    {
        auto const& files = p.subsystem<BlamFiles<halo_version>>();
        nlohmann::json objects = nlohmann::json::array();
        for(auto object : p.select<Model, NetworkInfo>())
        {
            auto const& model = object.get<Model>();
            auto const  it    = m_forged.find(object.get<NetworkInfo>().instance_id);
            if(it == m_forged.end() || !model.origin_object)
                continue;
            auto const& tag = *model.origin_object;
            Vecf3 const at  = model.position;
            Quatf const rot = model.rotation;
            objects.push_back({
                {"tag", std::string(blam::name_of(files.container, tag))},
                {"class", static_cast<u32>(tag.tag_class())},
                {"position", {at.x, at.y, at.z}},
                {"rotation", {rot.w, rot.x, rot.y, rot.z}},
                {"scale", model.scale},
                {"colors", model.change_colors},
                {"pose", pose_of(object.id()).animation},
                {"pose_frame", pose_of(object.id()).frame},
                {"respawns", it->second},
            });
        }
        nlohmann::json flags = nlohmann::json::array();
        for(auto const& flag : files.netgame_flags)
            flags.push_back({
                {"type", static_cast<u32>(flag.type)},
                {"team", flag.team_index},
                {"position", {flag.pos.x, flag.pos.y, flag.pos.z}},
            });
        nlohmann::json const doc{
            {"map", std::string(files.container.internal_name())},
            {"objects", std::move(objects)},
            {"flags", std::move(flags)},
        };
        auto text = doc.dump(2);
        auto file = layout_file(files);
        std::error_code ignored;
        std::filesystem::create_directories(std::filesystem::path(file.resource()).parent_path(), ignored);
        file.data_ro = semantic::SpanOver(text);
        if(!Coffee::FileCommit(file))
            cWarning("Failed to save the Forge layout to {}", file.resource());
        else
            cDebug("Forge layout saved: {} objects, to {}", doc["objects"].size(), file.resource());
    }

    /* The saved objects placed again, and the flags moved back */
    void load_layout(Proxy& p)
    {
        auto& files = p.subsystem<BlamFiles<halo_version>>();
        auto  file  = layout_file(files);
        if(!Coffee::FilePull(file))
        {
            cWarning("No Forge layout for this map at {}", file.resource());
            return;
        }
        auto const doc = nlohmann::json::parse(file.data(), nullptr, false);
        if(!doc.is_object())
            return;
        std::map<std::pair<std::string_view, u32>, blam::tag_t const*> by_name;
        blam::tag_index_view<halo_version> index(files.container);
        for(auto const& tag : index)
            if(tag.valid() && tag.matches(blam::tag_class_t::obje))
                by_name[{index.name_of(tag), static_cast<u32>(tag.tag_class())}] = &tag;
        auto const& net    = p.subsystem<NetworkState>();
        bool const  client = !net.clock_authority && net.client_state != NetworkState::ClientState::None;
        u32         placed = 0;
        for(auto const& entry : doc.value("objects", nlohmann::json::array()))
        {
            auto const tag = by_name.find({entry.value("tag", std::string()), entry.value("class", 0u)});
            auto const at  = entry.value("position", std::array<f32, 3>{});
            auto const rot = entry.value("rotation", std::array<f32, 4>{1.f, 0.f, 0.f, 0.f});
            if(tag == by_name.end())
                continue;
            SpawnObjectEvent spawn{
                .object       = tag->second->as_ref(),
                .position     = {at[0], at[1], at[2]},
                .rotation     = Quatf(rot[0], rot[1], rot[2], rot[3]),
                .server_owned = client,
                .respawns     = entry.value("respawns", false),
                .forged       = true,
                .scale        = entry.value("scale", 1.f),
                .pose         = entry.value("pose", -1),
                .pose_frame   = entry.value("pose_frame", -1),
                .change_colors = entry.value("colors", std::array<u32, 4>{}),
            };
            GameEvent ev{.type = GameEvent::SpawnObject};
            p.subsystem<GameEventBus>().inject(ev, &spawn);
            placed++;
        }
        auto const& saved = doc.value("flags", nlohmann::json::array());
        for(size_t i = 0; i < saved.size() && i < files.netgame_flags.size(); i++)
        {
            auto& flag = files.netgame_flags[i];
            if(saved[i].value("type", ~0u) != static_cast<u32>(flag.type) ||
               saved[i].value("team", ~0u) != flag.team_index)
                continue;
            auto const at = saved[i].value("position", std::array<f32, 3>{});
            flag.pos      = {at[0], at[1], at[2]};
        }
        files.flags_revision++;
        cDebug("Forge layout loaded: {} objects", placed);
    }

    /* ---- Netgame flags ---- */

    using flag_t = blam::scn::multiplayer_flag;

    /* The flags Forge moves: all but the hills, whose corners shape them */
    void refresh_flags(BlamFiles<halo_version> const& files)
    {
        if(files.flags_revision == m_flags_revision && files.load_generation == m_flags_generation)
            return;
        if(files.load_generation != m_flags_generation)
            m_carried.clear();
        m_flags_revision   = files.flags_revision;
        m_flags_generation = files.load_generation;
        m_flag_rows.clear();
        m_flag_info.clear();
        for(u32 i = 0; i < files.netgame_flags.size(); i++)
        {
            auto const& flag = files.netgame_flags[i];
            m_flag_info.push_back({flag.type, flag.team_index, flag.pos});
            if(flag.type != flag_t::hill_flag)
                m_flag_rows.push_back(i);
        }
    }

    std::u16string flag_label(u32 index) const
    {
        auto const& flag = m_flag_info[index];
        auto const  n    = widen(std::to_string(flag.team));
        switch(flag.type)
        {
        case flag_t::ctf_flag:
            return flag.team == 0 ? u"CTF flag (red)" : flag.team == 1 ? u"CTF flag (blue)" : u"CTF flag " + n;
        case flag_t::ctf_vehicle:
            return u"CTF vehicle " + n;
        case flag_t::oddball_spawn:
            return u"Oddball spawn " + n;
        case flag_t::race_track:
            return u"Race checkpoint " + n;
        case flag_t::race_vehicle:
            return u"Race vehicle " + n;
        case flag_t::vegas_bank:
            return u"Vegas bank " + n;
        case flag_t::teleport_from:
            return u"Teleporter entrance " + n;
        case flag_t::teleport_to:
            return u"Teleporter exit " + n;
        default:
            return u"Flag " + n;
        }
    }

    static Vecf3 flag_colour(flag_t::flag_type_t type, u16 team)
    {
        switch(type)
        {
        case flag_t::ctf_flag:
            return team == 0 ? Vecf3{1.5f, .2f, .15f} : Vecf3{.2f, .4f, 1.5f};
        case flag_t::oddball_spawn:
            return {1.5f, 1.2f, .2f};
        case flag_t::race_track:
            return {.3f, 1.5f, .3f};
        case flag_t::teleport_from:
        case flag_t::teleport_to:
            return {1.2f, .3f, 1.5f};
        default:
            return {1.2f, 1.2f, 1.2f};
        }
    }

    /* Where a carried flag would go: the surface looked at, or ahead */
    Vecf3 aimed_spot(Proxy& p, PlayerCamera const& camera)
    {
        Vecf3 const forward = glm::transpose(Matf3(camera.rotation)) * Vecf3{0.f, 0.f, -1.f};
        Physics::Event   ev{Physics::Event::Raycast};
        Physics::Raycast ray{
            .from           = camera.camera.position,
            .to             = camera.camera.position + forward * flag_reach,
            .structure_only = true,
        };
        p.subsystem<PhysicsBus>().process(ev, &ray);
        return ray.hit ? ray.point : camera.camera.position + forward * spawn_distance;
    }

    void put_down(Proxy& p, u32 index, PlayerCamera const& camera)
    {
        auto& files = p.subsystem<BlamFiles<halo_version>>();
        if(index >= files.netgame_flags.size())
            return;
        files.netgame_flags[index].pos = aimed_spot(p, camera);
        files.flags_revision++;
    }

    /* Each flag a marker, the carried one where it would go */
    void draw_flags(Proxy& p, u64 player, PlayerCamera const& camera, Vecf4 const& bounds)
    {
        auto&      extra_quads = p.subsystem<ScreenClear>().extra_quads;
        auto const carried     = m_carried.find(player);
        auto const mark = [&](Vecf3 const& at, Vecf3 const& colour, f32 scale) {
            Vecf4 const clip = camera.matrix * Vecf4(at, 1.f);
            if(clip.w <= 1e-4f)
                return;
            Vecf2 const ndc = Vecf2(clip) / clip.w;
            if(std::abs(ndc.x) > 1.f || std::abs(ndc.y) > 1.f)
                return;
            f32 const   size = bounds.w * .03f * scale;
            Vecf2 const spot{bounds.x + (ndc.x * .5f + .5f) * bounds.z, bounds.y + (ndc.y * .5f + .5f) * bounds.w};
            extra_quads.push_back({
                .position     = spot + Vecf2{-size / 2, size / 2},
                .size         = Vecf2{size, -size},
                .atlas_offset = Vecf2{0.f, 0.5f},
                .atlas_scale  = Vecf2{0.5f, 0.5f},
                .tint         = Vecf4(colour, .9f),
                .sampler      = forge_cursor_smp,
            });
        };
        for(u32 index : m_flag_rows)
        {
            auto const& flag = m_flag_info[index];
            if(carried != m_carried.end() && carried->second == index)
                mark(aimed_spot(p, camera), flag_colour(flag.type, flag.team), 1.6f);
            else
                mark(flag.pos + Vecf3{0.f, 0.f, .2f}, flag_colour(flag.type, flag.team), 1.f);
        }
    }

    void draw_menu(
        Proxy&              p,
        u64                 player,
        buttons_t const&    pressed,
        PlayerCamera const& camera,
        Vecf4 const&        bounds,
        f32                 fb_height)
    {
        refresh_catalog(p.subsystem<BlamFiles<halo_version>>(), p.subsystem<LoadingStatus>());
        auto& menu = m_menus[player];
        auto const* info = p.template get<PlayerInfo>(player);
        refresh_flags(p.subsystem<BlamFiles<halo_version>>());
        if(menu.section == section_t::bipeds)
            aim_biped(p, player, menu, camera);
        navigate(p, player, menu, pressed, camera, info && info->permissions.spawn);

        auto& extra_quads = p.subsystem<ScreenClear>().extra_quads;
        auto& text        = p.subsystem<ScreenText>().lines;
        Vecf2 const origin{
            bounds.x + screen_margin, bounds.y + screen_margin};
        /* Bottom of row slot k, slot 0 being the header */
        auto row_y = [&](u32 slot) {
            return origin.y + box_size - box_margin -
                   static_cast<f32>(slot + 1) * element_spacing;
        };
        /* Text is laid out top-down in window pixels */
        auto put_text = [&](std::u16string line, f32 x, u32 slot, Vecf4 color) {
            text.push_back({
                .text     = std::move(line),
                .baseline = {x, fb_height - (row_y(slot) + element_size * .3f)},
                .color    = color,
                .max_width = box_width - box_margin * 2 - icon_size * 2 - 12,
            });
        };

        // Forge menu background
        // Uses the middle of the arrow icon as a plain background
        extra_quads.push_back({
            .position = origin,
            .size = Vecf2{box_width, box_size},
            .atlas_offset = Vecf2{0.22f, 0.22f},
            .atlas_scale = Vecf2{0.02f, 0.02f},
            .tint = Vecf4{0, 0.75f, 1.f, 0.35f},
            .sampler = forge_cursor_smp,
        });

        u32 const rows = rows_of(menu);
        std::u16string header =
            menu.section == section_t::top
                ? u"Forge"
                : u"< " + (menu.group < 0 || menu.section != section_t::objects
                               ? std::u16string(section_titles[static_cast<size_t>(menu.section)])
                               : m_groups[menu.group].title);
        if(rows)
            header += u"  " + widen(std::to_string(menu.row + 1)) + u"/" +
                      widen(std::to_string(rows));
        put_text(header, origin.x + box_margin + 4, 0, Vecf4{0.6f, 0.9f, 1.f, 1.f});
        if(!rows)
            put_text(menu.section == section_t::bipeds ? u"Aim at a biped" : u"No map loaded", origin.x + box_margin + 4, 1, Vecf4{0.8f});

        for(u32 slot = 1; slot <= visible_rows; slot++)
        {
            u32 const idx = menu.scroll + slot - 1;
            if(idx >= rows)
                break;
            bool const selected = idx == menu.row;
            std::u16string label =
                menu.section == section_t::top      ? std::u16string(section_titles[idx])
                : menu.section == section_t::spawns ? weapon_group()->entries[idx].label
                : menu.section == section_t::flags  ? flag_label(m_flag_rows[idx])
                : menu.section == section_t::layout ? std::u16string(layout_rows[idx])
                : menu.section == section_t::bipeds ? biped_label(p, menu, idx)
                : menu.group < 0
                    ? m_groups[idx].title + u" (" +
                          widen(std::to_string(m_groups[idx].entries.size())) +
                          u")"
                    : m_groups[menu.group].entries[idx].label;
            put_text(
                std::move(label),
                origin.x + box_margin + icon_size + 8,
                slot,
                selected ? Vecf4{1.f} : Vecf4{0.75f, 0.9f, 1.f, 0.9f});
            if(!selected)
                continue;
            // Object picker select
            Vecf2 const select_box{origin.x + box_margin, row_y(slot)};
            extra_quads.push_back({
                .position = select_box,
                .size = Vecf2{box_width - box_margin * 2, element_size},
                .atlas_offset = Vecf2{0.22f, 0.22f},
                .atlas_scale = Vecf2{0.02f, 0.02f},
                .tint = Vecf4{0.9f, 0.2f, 0.f, 0.35f},
                .sampler = forge_cursor_smp,
            });
            // A button
            extra_quads.push_back({
                .position = select_box + Vecf2{
                    box_width - box_margin * 2 - icon_size - 2,
                    2 + icon_size,
                },
                .size = Vecf2{icon_size, -static_cast<f32>(icon_size)},
                .atlas_offset = Vecf2{0.5f, 0},
                .atlas_scale = Vecf2{0.5f, 0.5f},
                .tint = pressed.accept ? Vecf4{1}
                                                       : Vecf4{Vecf3{0.2f}, 1},
                .sampler = forge_cursor_smp,
            });
            // Spinner box arrow, left
            // extra_quads.push_back({
            //     .position = select_box + Vecf2{2, 2},
            //     .size = Vecf2{icon_size, icon_size},
            //     .atlas_offset = Vecf2{0, 0},
            //     .atlas_scale = Vecf2{0.5f, 0.5f},
            //     .tint = Vecf4{0.7f, 0.7f, 0.7f, 0.8f},
            //     .sampler = forge_cursor_smp,
            // });
        }

        /* Scrollbar when the list runs past the box */
        if(rows > visible_rows)
        {
            f32 const track_top    = row_y(0);
            f32 const track_bottom = row_y(visible_rows);
            f32 const track        = track_top - track_bottom;
            f32 const thumb =
                track * static_cast<f32>(visible_rows) / static_cast<f32>(rows);
            f32 const top =
                track_top - (track - thumb) * static_cast<f32>(menu.scroll) /
                                static_cast<f32>(rows - visible_rows);
            f32 const x = origin.x + box_width - box_margin / 2 - 2;
            extra_quads.push_back({
                .position = Vecf2{x, top - thumb},
                .size = Vecf2{4, thumb},
                .atlas_offset = Vecf2{0.22f, 0.22f},
                .atlas_scale = Vecf2{0.02f, 0.02f},
                .tint = Vecf4{0.7f, 0.9f, 1.f, 0.7f},
                .sampler = forge_cursor_smp,
            });
        }
    }

    /* Beside the menu while something is carried: how to work it */
    /* What the buttons do in Forge, by the seat's own input */
    void draw_legend(Proxy& p, PlayerCamera const& camera, Vecf4 const& bounds, f32 fb_height)
    {
        static constexpr std::array<std::u16string_view, 5> pad = {
            u"RT (hold): grab",
            u"LB + right stick: scale",
            u"LB + d-pad: turn",
            u"R3: pause / resume",
            u"D-pad, A, B: menu",
        };
        static constexpr std::array<std::u16string_view, 3> keys = {
            u"Right mouse (hold): grab",
            u"Z / middle mouse: pause",
            u"Arrows, Enter, Backspace: menu",
        };
        bool const  on_pad = camera.controller.index.has_value();
        auto const* lines  = on_pad ? pad.data() : keys.data();
        u32 const   count  = on_pad ? pad.size() : keys.size();
        static constexpr u32 legend_width = 250;
        f32 const   height = static_cast<f32>(count) * element_spacing * .7f + box_margin * 2;
        Vecf2 const origin{bounds.x + bounds.z - screen_margin - legend_width, bounds.y + screen_margin};
        p.subsystem<ScreenClear>().extra_quads.push_back({
            .position     = origin,
            .size         = Vecf2{legend_width, height},
            .atlas_offset = Vecf2{0.22f, 0.22f},
            .atlas_scale  = Vecf2{0.02f, 0.02f},
            .tint         = Vecf4{0, 0.75f, 1.f, 0.35f},
            .sampler      = forge_cursor_smp,
        });
        auto& text = p.subsystem<ScreenText>().lines;
        for(u32 i = 0; i < count; i++)
        {
            f32 const y = origin.y + height - box_margin - static_cast<f32>(i + 1) * element_spacing * .7f;
            text.push_back({
                .text      = std::u16string(lines[i]),
                .baseline  = {origin.x + box_margin + 4, fb_height - (y + element_size * .2f)},
                .color     = Vecf4{0.75f, 0.9f, 1.f, 0.9f},
                .max_width = legend_width - box_margin * 2,
            });
        }
    }

    void draw_help(Proxy& p, Vecf4 const& bounds, f32 fb_height)
    {
        static constexpr std::array<std::u16string_view, 3> lines = {
            u"Release RT: drop",
            u"LB + right stick: scale",
            u"LB + d-pad: turn",
        };
        static constexpr u32 help_width = 260;
        Vecf2 const origin{bounds.x + screen_margin + box_width + padding * 2, bounds.y + screen_margin};
        f32 const   height = static_cast<f32>(lines.size()) * element_spacing + box_margin * 2;
        p.subsystem<ScreenClear>().extra_quads.push_back({
            .position     = origin,
            .size         = Vecf2{help_width, height},
            .atlas_offset = Vecf2{0.22f, 0.22f},
            .atlas_scale  = Vecf2{0.02f, 0.02f},
            .tint         = Vecf4{0, 0.75f, 1.f, 0.35f},
            .sampler      = forge_cursor_smp,
        });
        auto& text = p.subsystem<ScreenText>().lines;
        for(u32 i = 0; i < lines.size(); i++)
        {
            f32 const y = origin.y + height - box_margin - static_cast<f32>(i + 1) * element_spacing;
            text.push_back({
                .text      = std::u16string(lines[i]),
                .baseline  = {origin.x + box_margin + 4, fb_height - (y + element_size * .3f)},
                .color     = Vecf4{0.75f, 0.9f, 1.f, 0.95f},
                .max_width = help_width - box_margin * 2,
            });
        }
    }

    void load_resources(gfx::api& api)
    {
        std::vector<u8> backing_store;
        auto const& desc = blam::loading::forge_ui_desc;
        auto data = gsl::span(
            blam::loading::forge_ui_data.data(),
            blam::loading::forge_ui_data.size());
        auto fmt = pix_fmt::R8;
        if(!api.feature_info().texture.swizzle)
        {
            // WebGL in particular does not have swizzle
            // So downgrade to RGBA8 here instead
            fmt = pix_fmt::RGBA8;
            for(auto px : data)
                for(auto _ : stl_types::range<>(4))
                    backing_store.push_back(px);
            data = gsl::span(backing_store.data(), backing_store.size());
        }
        forge_cursor = api.alloc_texture(gfx::textures::d2, fmt, 1);
        forge_cursor->alloc(size_3d<u32>(desc.width, desc.height, 1));
        forge_cursor->upload(data, Veci2{0, 0}, size_2d<i32>(desc.width, desc.height));
        if(api.feature_info().texture.swizzle)
            forge_cursor->set_swizzle(
                gfx::textures::swizzle_t::red,
                gfx::textures::swizzle_t::red,
                gfx::textures::swizzle_t::red,
                gfx::textures::swizzle_t::red);
        forge_cursor_smp = forge_cursor->sampler();
        forge_cursor_smp->alloc();
    }

    std::shared_ptr<gfx::texture_2d_t> forge_cursor;
    std::shared_ptr<gfx::sampler_t>    forge_cursor_smp;

    u32                                                m_catalog_generation{0};
    std::vector<group_t>                               m_groups;
    std::map<blam::tag_t const*, std::u16string>       m_folders;
    std::map<u64, menu_t>                              m_menus;
    std::map<u64, buttons_t>                           m_buttons;

    struct flag_info_t
    {
        flag_t::flag_type_t type;
        u16                 team;
        Vecf3               pos;
    };
    u32                      m_flags_revision{0};
    u32                      m_flags_generation{0};
    std::vector<u32>         m_flag_rows; /*!< Into the netgame flags, the menu's order */
    std::vector<flag_info_t> m_flag_info;
    std::map<u64, u32>       m_carried; /*!< Each player's flag in hand */

    using spawn_queue_t = GameEventBus::queue_type<SpawnObjectEvent>;
    std::vector<std::pair<u32, bool>> m_spawned;
    std::shared_ptr<spawn_queue_t> m_spawn_queue;
    std::map<u32, bool>            m_forged; /*!< Net ids placed in Forge, and whether each respawns */
    u32                            m_forged_generation{0};
    std::map<u64, pose_t>          m_poses;
    std::map<u32, pose_t>          m_unposed; /*!< By net id, from a layout just loaded */
    compo::time_point              m_last_time{};
    static constexpr f32     flag_reach = 40.f;
};

void alloc_forge_controller(compo::EntityContainer &e)
{
    auto& forge = e.register_subsystem_inplace<ForgeController>();
    /* After networking stamps the net id */
    forge.m_spawn_queue = e.subsystem_cast<GameEventBus>().addQueuedEventFunction<SpawnObjectEvent>(
        200, [&forge](GameEvent&, SpawnObjectEvent* spawn) {
            if(spawn->forged && !spawn->deferred && spawn->net_id && !SpawnObjectEvent::is_impostor(spawn->net_id))
            {
                forge.m_spawned.push_back({spawn->net_id, spawn->respawns});
                if(spawn->pose >= 0)
                    forge.m_unposed[spawn->net_id] = {spawn->pose, spawn->pose_frame};
            }
        });
}
