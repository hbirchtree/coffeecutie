#include "ui/ui_profile.h"

#include "ui/ui_data.h"
#include "ui/ui_game_setup.h"
#include "ui/ui.h"
#include "audio/sounds.h"
#include "caching/resource_creation.h"
#include "data.h"
#include "selected_version.h"

#include <coffee/core/CDebug>
#include <coffee/core/files/cfiles.h>
#include <nlohmann/json.hpp>

#include <filesystem>

using namespace Coffee::resource_literals;

/* As the community documents CE's player colour table */
std::array<PlayerProfile::color_t, 18> const PlayerProfile::colors{{
    {u"White", {1.f, 1.f, 1.f}},
    {u"Black", {.1f, .1f, .1f}},
    {u"Red", {.996f, 0.f, 0.f}},
    {u"Blue", {.008f, .004f, .89f}},
    {u"Gray", {.439f, .494f, .443f}},
    {u"Yellow", {1.f, 1.f, .004f}},
    {u"Green", {0.f, 1.f, .004f}},
    {u"Pink", {1.f, .337f, .725f}},
    {u"Purple", {.671f, .063f, .957f}},
    {u"Cyan", {.004f, 1.f, 1.f}},
    {u"Cobalt", {.392f, .576f, .929f}},
    {u"Orange", {1.f, .498f, 0.f}},
    {u"Teal", {.118f, .8f, .569f}},
    {u"Sage", {0.f, .392f, .004f}},
    {u"Brown", {.376f, .22f, .078f}},
    {u"Tan", {.776f, .612f, .424f}},
    {u"Maroon", {.616f, .043f, .055f}},
    {u"Salmon", {.961f, .6f, .62f}},
}};

namespace {

/* The first start's brightness test image ("colour master"): boxes in the
 * UI's 640x480, drawn in order, each a scene brightness that goes through
 * the game's exposure and gamma as the world does. Replace it here. */
struct master_box_t
{
    std::array<libc_types::f32, 4> box; /* x, y, width, height */
    libc_types::f32                scene;
};
constexpr std::array<master_box_t, 14> brightness_master{{
    /* A mark barely visible on black at the default brightness */
    {{60, 100, 250, 200}, 0.f},
    {{145, 190, 80, 20}, .075f},
    {{175, 160, 20, 80}, .075f},
    /* A mark just short of white, gone once it is too bright */
    {{330, 100, 250, 200}, 8.f},
    {{415, 190, 80, 20}, .9f},
    {{445, 160, 20, 80}, .9f},
    /* A ramp, doubling */
    {{60, 316, 60, 30}, .01f},
    {{125, 316, 60, 30}, .02f},
    {{190, 316, 60, 30}, .04f},
    {{255, 316, 60, 30}, .08f},
    {{320, 316, 60, 30}, .16f},
    {{385, 316, 60, 30}, .32f},
    {{450, 316, 60, 30}, .64f},
    {{515, 316, 60, 30}, 1.28f},
}};

std::string to_utf8(std::u16string const& text)
{
    std::string out;
    for(char16_t c : text)
        if(c < 0x80)
            out.push_back(static_cast<char>(c));
        else if(c < 0x800)
        {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        } else
        {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    return out;
}

std::u16string from_utf8(std::string const& text)
{
    std::u16string out;
    for(size_t i = 0; i < text.size();)
    {
        auto const c = static_cast<unsigned char>(text[i]);
        if(c < 0x80)
            out.push_back(c), i += 1;
        else if((c >> 5) == 6 && i + 1 < text.size())
            out.push_back(static_cast<char16_t>(((c & 0x1F) << 6) | (text[i + 1] & 0x3F))), i += 2;
        else if((c >> 4) == 14 && i + 2 < text.size())
            out.push_back(static_cast<char16_t>(((c & 0x0F) << 12) | ((text[i + 1] & 0x3F) << 6) | (text[i + 2] & 0x3F))),
                i += 3;
        else
            i += 1;
    }
    return out;
}

} // namespace

void PlayerProfile::load()
{
    auto file = "profiles.json"_config;
    if(!Coffee::FilePull(file))
        return;
    auto const doc = nlohmann::json::parse(file.data(), nullptr, false);
    if(!doc.is_object() || !doc.contains("profiles") || !doc["profiles"].is_array())
        return;
    std::vector<profile_t> loaded;
    for(auto const& entry : doc["profiles"])
    {
        profile_t profile;
        profile.name  = from_utf8(entry.value("name", std::string("Player")));
        profile.color = static_cast<libc_types::u16>(std::min<int>(entry.value("color", 0), colors.size() - 1));
        profile.level      = entry.value("level", profile.level);
        profile.difficulty = entry.value("difficulty", profile.difficulty);
        if(auto controls = entry.find("controls"); controls != entry.end() && controls->is_object())
        {
            profile.controls.invert_look   = controls->value("invert_look", profile.controls.invert_look);
            /* Profiles from before touch had its own follow the controller */
            profile.controls.invert_touch  = controls->value("invert_touch", profile.controls.invert_look);
            profile.controls.sensitivity   = controls->value("sensitivity", profile.controls.sensitivity);
            profile.controls.vibration     = controls->value("vibration", profile.controls.vibration);
            profile.controls.invert_flight = controls->value("invert_flight", profile.controls.invert_flight);
            profile.controls.sticks        = controls->value("sticks", profile.controls.sticks);
            profile.controls.buttons       = controls->value("buttons", profile.controls.buttons);
            profile.controls.auto_center   = controls->value("auto_center", profile.controls.auto_center);
            profile.controls.crouch        = controls->value("crouch", profile.controls.crouch);
        }
        loaded.push_back(std::move(profile));
    }
    if(!loaded.empty())
        profiles = std::move(loaded);
}

void PlayerProfile::save() const
{
    nlohmann::json doc{{"profiles", nlohmann::json::array()}};
    for(auto const& profile : profiles)
        doc["profiles"].push_back({
            {"name", to_utf8(profile.name)},
            {"color", profile.color},
            {"level", profile.level},
            {"difficulty", profile.difficulty},
            {"controls",
             {
                 {"invert_look", profile.controls.invert_look},
                 {"invert_touch", profile.controls.invert_touch},
                 {"sensitivity", profile.controls.sensitivity},
                 {"vibration", profile.controls.vibration},
                 {"invert_flight", profile.controls.invert_flight},
                 {"sticks", profile.controls.sticks},
                 {"buttons", profile.controls.buttons},
                 {"auto_center", profile.controls.auto_center},
                 {"crouch", profile.controls.crouch},
             }},
        });
    auto       text = doc.dump(2);
    auto       file = "profiles.json"_config;
    /* A first run's config directory may not exist yet */
    std::error_code ignored;
    std::filesystem::create_directories(std::filesystem::path(file.resource()).parent_path(), ignored);
    file.data_ro    = semantic::SpanOver(text);
    if(!Coffee::FileCommit(file))
        Coffee::Logging::cWarning("Failed to save profiles to {}", file.resource());
}

void alloc_profile_provider(compo::EntityContainer& e)
{
    using controls_t = PlayerProfile::controls_t;
    using func_t     = blam::ui_element::function_t;
    using input_t    = UIDataSource::data_function_t;
    using u16        = libc_types::u16;

    auto& profile = e.register_subsystem_inplace<PlayerProfile>();
    auto& data    = e.subsystem_cast<UIDataSource>();
    profile.load();

    /* The control spinners edit the profile being edited, kept on disk as they change */
    auto bind = [&data, &profile](std::string_view widget, u16 controls_t::* field) {
        data.bind_value(
            widget,
            [&profile, field] { return profile.edited().controls.*field; },
            [&profile, field](u16 value) {
                profile.edited().controls.*field = value;
                profile.save();
            });
    };
    /* YES, NO, then one of controller and touch inverted */
    data.bind_value(
        "invert_joystick_spinner",
        [&profile]() -> u16 {
            auto const& c = profile.edited().controls;
            if(c.invert_look == c.invert_touch)
                return c.invert_look;
            return c.invert_look == 0 ? 2 : 3;
        },
        [&profile](u16 value) {
            auto& c        = profile.edited().controls;
            c.invert_look  = value == 0 || value == 2 ? 0 : 1;
            c.invert_touch = value == 0 || value == 3 ? 0 : 1;
            profile.save();
        });
    bind("controller_sensitivity_spinner", &controls_t::sensitivity);
    bind("controller_vibration_spinner", &controls_t::vibration);
    bind("flight_controls_spinner", &controls_t::invert_flight);
    bind("auto_center_spinner", &controls_t::auto_center);
    bind("joystick_config_spinner", &controls_t::sticks);
    bind("button_config_spinner", &controls_t::buttons);
    /* Past the Xbox's own choices */
    data.bind_extra_items("invert_joystick_spinner", {u"PAD ONLY", u"TOUCH ONLY"});
    data.bind_extra_items("joystick_config_spinner", {u"ONE STICK"});
    data.bind_extra_items("button_config_spinner", {u"BUMPER JUMPER"});

    /* Keyboard text; an empty name keeps the keyboard up */
    data.on_function(func_t::player_profile_change_name, [&profile](UIFunctionCall const& call) {
        if(call.text.empty())
            return ui_result_t::failed;
        profile.edited().name = call.text;
        return ui_result_t::ok;
    });
    data.on_function(func_t::mp_profile_change_name, [&profile](UIFunctionCall const& call) {
        if(call.text.empty())
            return ui_result_t::failed;
        profile.game_setting_name = call.text;
        return ui_result_t::ok;
    });

    /* Picking one to edit; with nothing picked, a new one */
    auto edit_selected = [&profile](UIFunctionCall const& call) {
        if(call.selected && *call.selected < profile.profiles.size())
            profile.editing = *call.selected;
        else
        {
            auto const number = std::to_string(profile.profiles.size() + 1);
            profile.profiles.push_back({.name = u"Player " + std::u16string(number.begin(), number.end())});
            profile.editing = static_cast<u16>(profile.profiles.size() - 1);
        }
        return ui_result_t::ok;
    };
    data.on_function(func_t::create_edit_player_profile, edit_selected);
    /* Editing, or deleting once confirmed, the one picked */
    auto pick_selected = [&profile](UIFunctionCall const& call) {
        if(call.selected && *call.selected < profile.profiles.size())
            profile.editing = *call.selected;
        return ui_result_t::ok;
    };
    data.on_function(func_t::player_profile_begin_editing, pick_selected);
    data.on_function(func_t::request_del_player_profile, pick_selected);
    auto saved = [&profile](UIFunctionCall const&) {
        profile.save();
        return ui_result_t::ok;
    };
    for(auto fn : {
            func_t::player_profile_end_editing,
            func_t::player_profile_save_changes,
            func_t::plyr_prf_save_cntl_settings,
            func_t::plyr_prf_save_adv_cntl_set,
        })
        data.on_function(fn, saved);
    data.on_function(func_t::final_del_player_profile, [&profile](UIFunctionCall const&) {
        if(profile.profiles.size() > 1 && profile.editing < profile.profiles.size())
            profile.profiles.erase(profile.profiles.begin() + profile.editing);
        else
            profile.profiles = {PlayerProfile::profile_t{}};
        profile.editing = profile.selected = 0;
        profile.save();
        return ui_result_t::ok;
    });

    /* Profiles as a list, for the manager and the split screen lobby */
    auto profile_list = [&profile] {
        return UIDataSource::list_t{
            .count = [&profile] { return static_cast<u16>(profile.profiles.size()); },
            .get   = [&profile] { return profile.selected; },
            .set   = [&profile](u16 value) {
                profile.selected = std::min<u16>(value, static_cast<u16>(profile.profiles.size() - 1));
            },
            .text = [&profile](std::string_view widget, u16 item) {
                if(item >= profile.profiles.size() || widget.find("desc") != std::string_view::npos)
                    return std::u16string{};
                return profile.profiles[item].name;
            },
            .image = [&profile](u16 item) {
                return item < profile.profiles.size() ? profile.profiles[item].color : u16(0);
            },
        };
    };
    /* The 3-wide list's items are a template: the name, and the profile's
     * campaign level, difficulty and controls under the tag's own labels */
    auto wide = profile_list();
    wide.text = [&e, &profile](std::string_view widget, u16 item) {
        if(item >= profile.profiles.size())
            return std::u16string{};
        auto const& at   = profile.profiles[item];
        auto const  pick = [&e](std::string_view list, size_t index) {
            auto const strings = ui_strings(e, list);
            return index < strings.size() ? strings[index] : std::u16string{};
        };
        if(widget.ends_with("_name"))
            return at.name;
        if(widget == "current_level")
            return pick("ui\\shell\\main_menu\\map_list", at.level);
        if(widget == "skill_level")
            return pick("ui\\shell\\main_menu\\player_profiles_select\\difficulty_names", at.difficulty);
        /* Profiles only have the default controller set */
        if(widget == "joystick_controls")
            return pick("ui\\shell\\main_menu\\player_profiles_select\\joystick_set_short_descriptions", 0);
        return std::u16string{};
    };
    wide.keeps = [&profile](std::string_view widget, u16 item) {
        return item < profile.profiles.size() && widget.ends_with("_label");
    };
    data.bind_list(input_t::player_profile_list_update_3wide, std::move(wide));

    /* The edited profile's colour */
    data.bind_list(
        input_t::color_picker_update,
        UIDataSource::list_t{
            .count = [] { return static_cast<u16>(PlayerProfile::colors.size()); },
            .get   = [&profile] { return profile.edited().color; },
            .set   = [&profile](u16 value) {
                profile.edited().color = std::min<u16>(value, PlayerProfile::colors.size() - 1);
            },
            .text = [](std::string_view widget, u16 item) {
                if(item >= PlayerProfile::colors.size() || widget.find("desc") != std::string_view::npos)
                    return std::u16string{};
                return std::u16string(PlayerProfile::colors[item].name);
            },
            .image = [](u16 item) { return item; },
        });
    data.on_function(func_t::color_picker_select_color, [&profile](UIFunctionCall const& call) {
        if(call.selected)
            profile.edited().color = std::min<u16>(*call.selected, PlayerProfile::colors.size() - 1);
        profile.save();
        return ui_result_t::ok;
    });

    /* Split screen lobby; the seat of a quadrant's event is its controller */
    auto& lobby = e.register_subsystem_inplace<LocalLobby>();
    /* A quadrant's spinner picks its own controller's profile */
    auto small = profile_list();
    small.get  = [&data, &lobby, &profile] {
        auto const seat = data.seat();
        return seat < lobby.profile.size() ? static_cast<u16>(lobby.profile[seat]) : profile.selected;
    };
    small.set = [&data, &lobby, &profile](u16 value) {
        auto const seat = data.seat();
        value           = std::min<u16>(value, static_cast<u16>(profile.profiles.size() - 1));
        if(seat < lobby.profile.size())
            lobby.profile[seat] = value;
        else
            profile.selected = value;
    };
    data.bind_list(input_t::player_profile_small_menu_update, std::move(small));
    auto const seat_color = [&data, &lobby, &profile]() -> std::optional<libc_types::i32> {
        auto const at = static_cast<size_t>(lobby.profile_of(data.seat()));
        if(at >= profile.profiles.size())
            return std::nullopt;
        return profile.profiles[at].color;
    };
    data.bind_image("qtr_screen_profile_color_pic", seat_color);
    data.bind_index(input_t::get_active_plyr_profile_color, seat_color);
    /* Back in a quadrant undoes its step: the pick, then the join */
    data.bind_back("qtr_screen_profile_select", [&lobby](libc_types::u32 seat) { lobby.leave(seat); });
    data.bind_back("qtr_screen_profile_selected", [&lobby](libc_types::u32 seat) {
        if(seat < lobby.profile_chosen.size())
            lobby.profile_chosen[seat] = false;
    });
    data.on_function(func_t::clear_multiplayer_player_joins, [&lobby](UIFunctionCall const&) {
        lobby                = {};
        lobby.keyboard_apart = true;
        return ui_result_t::ok;
    });
    data.on_function(func_t::join_controller_to_mp_game, [&lobby](UIFunctionCall const& call) {
        if(call.seat >= lobby.joined.size())
            return ui_result_t::failed;
        /* A newcomer evens out the teams */
        std::array<int, 2> sizes{};
        for(libc_types::u32 i = 0; i < lobby.joined.size(); ++i)
            if(lobby.joined[i])
                sizes[static_cast<size_t>(lobby.team[i] & 1)]++;
        if(!lobby.joined[call.seat])
            lobby.team[call.seat] = sizes[1] < sizes[0] ? 1 : 0;
        lobby.join(call.seat);
        Coffee::Logging::cDebug("UI: controller {} joined", call.seat);
        return ui_result_t::ok;
    });
    /* Left and right on the pregame screen move the pressing controller over */
    data.on_function(func_t::swap_player_team, [&lobby](UIFunctionCall const& call) {
        if(call.seat >= lobby.joined.size() || !lobby.joined[call.seat])
            return ui_result_t::failed;
        lobby.team[call.seat] ^= 1;
        return ui_result_t::ok;
    });
    /* The campaign's profile screen: each controller picks its own */
    data.on_function(func_t::sp_reset_controller_choices, [&lobby](UIFunctionCall const&) {
        lobby.profile        = {};
        lobby.profile_chosen = {};
        lobby.order.clear();
        /* A campaign's first player has the keyboard and a controller */
        lobby.keyboard_apart = false;
        lobby.keyboard_slot.reset();
        return ui_result_t::ok;
    });
    data.on_function(func_t::sp_set_p1_controller_choice, [](UIFunctionCall const&) { return ui_result_t::ok; });
    data.on_function(func_t::plyr_prof_set_for_game_3wide, [&lobby, &profile](UIFunctionCall const& call) {
        if(call.seat >= lobby.profile.size())
            return ui_result_t::failed;
        lobby.profile_chosen[call.seat] = true;
        lobby.profile[call.seat] =
            call.selected && *call.selected < profile.profiles.size() ? *call.selected : profile.selected;
        /* Seats go to controllers in the order they picked */
        if(std::find(lobby.order.begin(), lobby.order.end(), call.seat) == lobby.order.end())
            lobby.order.push_back(call.seat);
        Coffee::Logging::cDebug("UI: controller {} plays profile {}", call.seat, lobby.profile[call.seat]);
        return ui_result_t::ok;
    });
    data.on_function(
        func_t::plyr_prof_set_for_game_1wide, [&lobby](UIFunctionCall const& call) {
            if(call.seat >= lobby.joined.size() || !lobby.joined[call.seat])
                return ui_result_t::failed;
            lobby.profile_chosen[call.seat] = true;
            /* The quadrant's spinner already holds the pick */
            Coffee::Logging::cDebug("UI: controller {} chose profile {}", call.seat, lobby.profile[call.seat]);
            return ui_result_t::ok;
        });

    /* The description's "Current Profile:" line is completed by the engine;
     * it ends in the last colon whatever the language */
    data.bind_text(
        "profile_edit_extended_desc_text", [&profile](std::u16string_view text) {
            std::u16string out(text);
            if(auto at = out.find_last_of(u":："); at != std::u16string::npos)
                out.insert(at + 1, u" " + profile.edited().name);
            return out;
        });
    data.bind_text("current_profile_name", [&profile](std::u16string_view) { return profile.edited().name; });

    /* Settings the map has no screen for, below the advanced controls; each
     * change applies at once and goes to config.json */
    using row_t = UIDataSource::extra_row_t;
    auto toggle = [&e](std::u16string label, auto field) {
        return row_t{
            .label  = std::move(label),
            .values = {u"OFF", u"ON"},
            .get    = [&e, field] { return static_cast<u16>(field(e) ? 1 : 0); },
            .set    = [&e, field](u16 value) {
                field(e) = value != 0;
                save_settings(e);
            },
        };
    };
    /* A setting with a few levels, low to high, each a value of it; the
     * nearest shows */
    auto levels = [&e](std::u16string label, std::vector<float> steps, auto field) {
        std::vector<std::u16string> shown;
        for(size_t i = 0; i < steps.size(); i++)
        {
            auto const number = std::to_string(i + 1);
            shown.push_back(std::u16string(number.begin(), number.end()));
        }
        return row_t{
            .label  = std::move(label),
            .values = std::move(shown),
            .get    = [&e, steps, field] {
                u16 best = 0;
                for(u16 i = 1; i < steps.size(); i++)
                    if(std::abs(steps[i] - field(e)) < std::abs(steps[best] - field(e)))
                        best = i;
                return best;
            },
            .set = [&e, steps, field](u16 value) {
                field(e) = steps.at(std::min<size_t>(value, steps.size() - 1));
                save_settings(e);
            },
        };
    };
    auto params = [](compo::EntityContainer& e) -> RenderingParameters& {
        return e.subsystem_cast<RenderingParameters>();
    };
    /* Off, or the size of a cascade's tile */
    auto shadows = [&] {
        static constexpr std::array<libc_types::u32, 3> sizes{1024, 2048, 4096};
        return row_t{
            .label  = u"SHADOWS",
            .values = {u"OFF", u"LOW", u"MEDIUM", u"HIGH"},
            .get    = [&e, params] {
                auto const& p = params(e);
                if(!p.shadows)
                    return u16(0);
                u16 best = 0;
                for(u16 i = 1; i < sizes.size(); i++)
                    if(std::abs(static_cast<i32>(sizes[i]) - static_cast<i32>(p.shadow_resolution)) <
                       std::abs(static_cast<i32>(sizes[best]) - static_cast<i32>(p.shadow_resolution)))
                        best = i;
                return static_cast<u16>(best + 1);
            },
            .set = [&e, params](u16 value) {
                params(e).shadows = value > 0;
                if(value > 0)
                    params(e).shadow_resolution = sizes.at(std::min<size_t>(value - 1, sizes.size() - 1));
                save_settings(e);
            },
        };
    };
    /* A setting the GPU cannot run shows as such and does not change */
    auto unavailable = [](std::u16string label) {
        return row_t{
            .label  = std::move(label),
            .values = {u"N/A"},
            .get    = [] { return u16(0); },
            .set    = [](u16) {},
        };
    };
    auto& gpu       = e.subsystem_cast<gfx::system>();
    auto  occlusion = [&] {
        /* Its normals are a second colour target */
        if(!gpu.feature_info().rendertarget.readdraw_buffers)
            return unavailable(u"AMBIENT OCCLUSION");
        return toggle(u"AMBIENT OCCLUSION", [params](compo::EntityContainer& e) -> bool& { return params(e).ssao; });
    };
    auto reflections = [&] {
        if(!screen_samplers(gpu))
            return unavailable(u"REFLECTIONS");
        return toggle(u"REFLECTIONS", [params](compo::EntityContainer& e) -> bool& { return params(e).ssr; });
    };
    auto bump_maps = [&] {
        return toggle(u"BUMP MAPS", [params](compo::EntityContainer& e) -> bool& { return params(e).bump_maps; });
    };
    /* LOD scale: larger keeps finer models further out */
    auto model_detail = [&] {
        return levels(u"MODEL DETAIL", {.5f, 1.f, 2.f},
                      [params](compo::EntityContainer& e) -> float& { return params(e).lod_scale; });
    };
    /* Mip bias: positive blurs */
    auto texture_detail = [&] {
        return levels(u"TEXTURE DETAIL", {2.f, 1.f, 0.f},
                      [params](compo::EntityContainer& e) -> float& { return params(e).tex_res; });
    };
    /* Top mip levels dropped at load, saving memory and decode time; small
     * textures keep 64px. Applies from the next map */
    auto texture_resolution = [&e, params] {
        return row_t{
            .label  = u"TEXTURE RESOLUTION",
            .values = {u"FULL", u"1/2", u"1/4", u"1/8"},
            .get    = [&e, params] { return static_cast<u16>(std::min<u32>(params(e).mipmap_bias, 3)); },
            .set    = [&e, params](u16 value) {
                params(e).mipmap_bias = std::min<u32>(value, 3);
                save_settings(e);
            },
        };
    };
    /* Share of the tags' particles spawned: weapon fire is heavy on slow GPUs */
    auto particles = [&e, params] {
        static constexpr std::array<float, 3> steps{.25f, .5f, 1.f};
        return row_t{
            .label  = u"PARTICLES",
            .values = {u"LOW", u"MEDIUM", u"HIGH"},
            .get    = [&e, params] {
                auto const value = params(e).particle_density;
                return static_cast<u16>(value < .375f ? 0 : value < .75f ? 1 : 2);
            },
            .set = [&e, params](u16 value) {
                params(e).particle_density = steps.at(std::min<size_t>(value, steps.size() - 1));
                save_settings(e);
            },
        };
    };
    /* The world's share of the window, in tenths; the HUD stays sharp */
    auto resolution = [&e, params] {
        std::vector<std::u16string> shown;
        for(int pct = 30; pct <= 100; pct += 10)
        {
            auto const text = std::to_string(pct) + "%";
            shown.emplace_back(text.begin(), text.end());
        }
        return row_t{
            .label  = u"RESOLUTION",
            .values = std::move(shown),
            .get    = [&e, params] {
                auto const tenths = std::lround(params(e).render_scale * 10.f);
                return static_cast<u16>(std::clamp<long>(tenths, 3, 10) - 3);
            },
            .set = [&e, params](u16 value) {
                params(e).render_scale = static_cast<f32>(std::min<u16>(value, 7) + 3) / 10.f;
                save_settings(e);
            },
        };
    };
    auto antialiasing = [&e, post = [](compo::EntityContainer& e) -> PostProcessParameters& {
                                 return e.subsystem_cast<PostProcessParameters>();
                             }] {
        return row_t{
            .label  = u"ANTI-ALIASING",
            .values = {u"OFF", u"FXAA"},
            .get    = [&e, post] { return static_cast<u16>(post(e).fxaa); },
            .set    = [&e, post](u16 value) {
                post(e).fxaa = value != 0;
                save_settings(e);
            },
        };
    };
    auto bloom = [&e, &gpu = e.subsystem_cast<gfx::system>(), post = [](compo::EntityContainer& e) -> PostProcessParameters& {
                                 return e.subsystem_cast<PostProcessParameters>();
                             }] {
        /* Drawn in the composite, which GL ES 2 does without */
        if(std::get<0>(gpu.api_version()) == 2)
            return row_t{.label = u"BLOOM", .values = {u"N/A"}, .get = [] { return u16(0); }, .set = [](u16) {}};
        return row_t{
            .label  = u"BLOOM",
            .values = {u"OFF", u"WEAK", u"MEDIUM", u"STRONG"},
            .get    = [&e, post] { return static_cast<u16>(std::clamp(post(e).glow, 0, 3)); },
            .set    = [&e, post](u16 value) {
                post(e).glow = std::min<i32>(value, 3);
                save_settings(e);
            },
        };
    };
    /* Eases resolution and particles while frames run long of a frame rate */
    auto auto_quality = [&e, params] {
        static constexpr std::array<u32, 4> rates{0, 30, 60, 120};
        return row_t{
            .label  = u"AUTO QUALITY",
            .values = {u"OFF", u"30 FPS", u"60 FPS", u"120 FPS"},
            .get    = [&e, params] {
                return static_cast<u16>(std::find(rates.begin(), rates.end(), params(e).auto_quality_fps) - rates.begin()) % rates.size();
            },
            .set = [&e, params](u16 value) {
                params(e).auto_quality_fps = rates.at(std::min<size_t>(value, rates.size() - 1));
                save_settings(e);
            },
        };
    };
    /* Over each game's own exposure and gamma */
    auto post = [](compo::EntityContainer& e) -> PostProcessParameters& {
        return e.subsystem_cast<PostProcessParameters>();
    };
    /* Ten steps each side of 1, evenly spaced in log terms */
    auto around_one = [](f32 low, f32 high) {
        std::vector<float> steps;
        for(int i = -10; i <= 10; i++)
            steps.push_back(std::pow(i < 0 ? low : high, std::abs(i) / 10.f));
        return steps;
    };
    auto brightness = [&] {
        return levels(u"BRIGHTNESS", around_one(.3f, 2.f),
                      [post](compo::EntityContainer& e) -> float& { return post(e).user_exposure; });
    };
    /* The first start's check, opened by setup_config: left and right step
     * the brightness, A keeps it, B goes back to the default */
    {
        auto const steps     = around_one(.3f, 2.f);
        auto const nearest   = [&e, steps, post] {
            u16 best = 0;
            for(u16 i = 1; i < steps.size(); i++)
                if(std::abs(steps[i] - post(e).user_exposure) < std::abs(steps[best] - post(e).user_exposure))
                    best = i;
            return best;
        };
        auto const confirmed = std::make_shared<bool>(false);
        data.bind_canvas(
            "brightness",
            {
                .elements =
                    [&e, steps, nearest, post] {
                        using element_t = UIDataSource::canvas_t::element_t;
                        auto const& pp    = post(e);
                        /* As screen_clear.frag draws the world */
                        auto const shown = [&pp](f32 scene) {
                            f32 const x = pp.tonemap ? scene / (scene + 1.f) : scene;
                            return std::min(
                                std::pow(std::max(pp.exposure * pp.user_exposure * x, 0.f), 1.f / (pp.gamma * pp.user_gamma)),
                                1.f);
                        };
                        std::vector<element_t> out = {
                            {.box = {0, 0, 640, 480}, .fill = {0, 0, 0, 1}},
                            {.box = {40, 40, 560, 40}, .text = u"BRIGHTNESS", .bright = true},
                        };
                        for(auto const& part : brightness_master)
                        {
                            f32 const v = shown(part.scene);
                            out.push_back({.box = part.box, .fill = {v, v, v, 1}});
                        }
                        auto const level = std::to_string(nearest() + 1) + " OF " + std::to_string(steps.size());
                        out.push_back({.box  = {40, 360, 560, 48},
                                       .text = u"Adjust until the mark on the dark side is barely visible, and the one on the light side still shows."});
                        out.push_back({.box = {40, 412, 560, 24}, .text = from_utf8(level), .bright = true, .centred = true});
                        out.push_back({.box = {40, 444, 560, 24}, .text = u"LEFT/RIGHT=ADJUST  A=ACCEPT  B=DEFAULT"});
                        /* A button per step, so moving the focus is the adjustment */
                        for(size_t i = 0; i < steps.size(); i++)
                            out.push_back({.box = {0, 0, 0, 0}, .button = true});
                        return out;
                    },
                .press =
                    [&e, confirmed](u16) {
                        *confirmed = true;
                        UIEvent      ev{.type = UIEvent::navigation};
                        UINavigation back{.action = UINavigation::back};
                        e.subsystem_cast<UIEventBus>().inject(ev, &back);
                    },
                .leave =
                    [&e, confirmed, post] {
                        if(!std::exchange(*confirmed, false))
                            post(e).user_exposure = 1.f;
                        save_settings(e);
                    },
                .focus = [&e, steps, post](u16 button) { post(e).user_exposure = steps.at(std::min<size_t>(button, steps.size() - 1)); },
                .start = nearest,
            });
    }
    auto gamma = [&] {
        return levels(u"GAMMA", around_one(.5f, 1.6f),
                      [post](compo::EntityContainer& e) -> float& { return post(e).user_gamma; });
    };
    /* Off where clip distances misbehave (Adreno) */
    auto legs = [&] {
        return toggle(u"FIRST-PERSON LEGS",
                      [params](compo::EntityContainer& e) -> bool& { return params(e).first_person_legs; });
    };
    /* GL ES 2's renderer: the tags' own materials and effects, or plain */
    auto enhanced = [&] {
        return toggle(u"ENHANCED", [params](compo::EntityContainer& e) -> bool& { return params(e).legacy_enhanced; });
    };
    bool const legacy = std::get<0>(gpu.api_version()) == 2;
    auto lightmaps = [&] {
        return toggle(u"LIGHTMAPS", [params](compo::EntityContainer& e) -> bool& { return params(e).render_lightmaps; });
    };
    auto legacy_renderer = [&] {
        return toggle(u"LEGACY RENDERER (RESTART)",
                      [params](compo::EntityContainer& e) -> bool& { return params(e).legacy_renderer; });
    };
    /* Asked for as the window is made, so it takes a restart */
    auto hdr = [&] {
        return toggle(u"HDR (RESTART)", [params](compo::EntityContainer& e) -> bool& { return params(e).hdr; });
    };
    auto relay_only = [&] {
        return toggle(u"RELAY ONLY", [](compo::EntityContainer& e) -> bool& {
            return e.subsystem_cast<NetworkConfig>().relay_only;
        });
    };
    /* What the server list asks; set with --gateway */
    auto gateway = [&] {
        auto const& url = e.subsystem_cast<NetworkConfig>().gateway_url;
        std::u16string shown;
        for(char c : url.empty() ? std::string("NONE") : url)
            shown.push_back(static_cast<char16_t>(c));
        return row_t{
            .label  = u"GATEWAY",
            .values = {std::move(shown)},
            .get    = [] { return u16(0); },
            .set    = [](u16) {},
        };
    };
    auto cut_dialogue = [&] {
        return toggle(u"CUT DIALOGUE", [](compo::EntityContainer& e) -> bool& {
            return e.subsystem_cast<SoundPreferences>().cut_lines;
        });
    };

    auto output = [&e] {
        using semantic::concepts::sound::output_mode_t;
        return row_t{
            .label  = u"OUTPUT",
            .values = {u"HEADPHONES", u"2.0 SPEAKERS", u"5.1 SPEAKERS", u"7.1 SPEAKERS"},
            .get    = [&e] { return static_cast<u16>(e.subsystem_cast<SoundPreferences>().output); },
            .set    = [&e](u16 value) {
                e.subsystem_cast<SoundPreferences>().output =
                    static_cast<output_mode_t>(std::min<u16>(value, static_cast<u16>(output_mode_t::surround_7_1)));
                save_settings(e);
            },
        };
    };

    /* dB over the whole mix */
    auto tone = [&e, unavailable](std::u16string label, f32 step, f32 SoundPreferences::*field) {
        if(!e.subsystem_cast<SoundPreferences>().tone_controls)
            return unavailable(std::move(label));
        std::vector<std::u16string> shown;
        for(int i = 0; i <= 6; i++)
        {
            auto const text = std::to_string(static_cast<int>(step) * i) + " DB";
            shown.emplace_back(text.begin(), text.end());
        }
        return row_t{
            .label  = std::move(label),
            .values = std::move(shown),
            .get    = [&e, step, field] {
                return static_cast<u16>(std::clamp<long>(std::lround(e.subsystem_cast<SoundPreferences>().*field / step), 0, 6));
            },
            .set = [&e, step, field](u16 value) {
                e.subsystem_cast<SoundPreferences>().*field = step * static_cast<f32>(std::min<u16>(value, 6));
                save_settings(e);
            },
        };
    };
    auto bass   = [&] { return tone(u"BASS BOOST", 2.f, &SoundPreferences::bass); };
    auto treble = [&] { return tone(u"TREBLE CUT", -2.f, &SoundPreferences::treble); };

    /* What the texture pack adds; does nothing without one */
    auto pack_toggle = [&](std::u16string label, bool RenderingParameters::* field) {
        return toggle(std::move(label), [params, field](compo::EntityContainer& e) -> bool& { return params(e).*field; });
    };
    /* Rounded models, then moved by the pack's height maps as well */
    auto tessellation = [&] {
        if(!tessellates(gpu))
            return unavailable(u"TESSELLATION");
        return row_t{
            .label  = u"TESSELLATION",
            .values = {u"OFF", u"ROUNDED", u"DETAILED"},
            .get    = [&e, params] {
                auto const& p = params(e);
                return static_cast<u16>(!p.tessellation ? 0 : p.model_relief ? 2 : 1);
            },
            .set = [&e, params](u16 value) {
                params(e).tessellation = value > 0;
                params(e).model_relief = value > 1;
                save_settings(e);
            },
        };
    };
    auto wind = [&] {
        return row_t{
            .label  = u"WIND",
            .values = {u"OFF", u"GENTLE", u"FULL"},
            .get    = [&e, params] { return static_cast<u16>(params(e).wind <= 0.f ? 0 : params(e).wind < .75f ? 1 : 2); },
            .set    = [&e, params](u16 value) {
                params(e).wind = std::array{0.f, .5f, 1.f}.at(std::min<u16>(value, 2));
                save_settings(e);
            },
        };
    };
    auto enhancements = [&] {
        return std::vector<row_t>{
            shadows(),
            occlusion(),
            reflections(),
            bump_maps(),
            pack_toggle(u"PARALLAX", &RenderingParameters::parallax),
            pack_toggle(u"MODEL NORMAL MAPS", &RenderingParameters::model_normals),
            tessellation(),
            pack_toggle(u"SKIN", &RenderingParameters::skin),
            pack_toggle(u"FULLER TREES", &RenderingParameters::lush_plants),
            pack_toggle(u"GRASS", &RenderingParameters::grass),
            wind(),
        };
    };
    /* Their own page, on the screen of the rows that open it */
    auto enhancements_page = [&](std::string name, std::string_view screen, std::string list) {
        data.bind_page(name, {.title = u"ENHANCEMENTS", .screen = std::string(screen), .list = std::move(list), .rows = enhancements()});
        return row_t{
            .label  = u"ENHANCEMENTS",
            .values = {},
            .get    = [] { return u16(0); },
            .set    = [](u16) {},
            .page   = std::move(name),
        };
    };

    auto graphics = [&](std::optional<row_t> more) {
        if(legacy)
            return std::vector<row_t>{enhanced(), resolution(), auto_quality(), lightmaps(), texture_resolution(), particles(), legacy_renderer()};
        std::vector<row_t> rows{brightness(), gamma(), resolution(), auto_quality(), antialiasing(), bloom(), model_detail(), texture_detail(), texture_resolution(), particles(), legs()};
        if(more)
            rows.insert(rows.begin() + 6, std::move(*more));
        if constexpr(compile_info::platform::is_android)
            rows.push_back(hdr());
        rows.push_back(legacy_renderer());
        return rows;
    };

    /* Xbox: pages of them off the profile edit list, each on the advanced
     * controls screen's layout */
    if constexpr(std::is_same_v<halo_version, blam::xbox_version_t>)
    {
        static constexpr std::string_view screen =
            "ui\\shell\\main_menu\\settings_select\\player_setup\\player_profile_edit\\advanced_controls\\advanced_"
            "controls_screen";
        auto page = [&data](std::string name, std::u16string title, std::vector<row_t> rows) {
            data.bind_page(name, {.title = title, .screen = std::string(screen), .list = "advanced_controls_menu", .rows = std::move(rows)});
            return row_t{
                .label  = std::move(title),
                .values = {},
                .get    = [] { return u16(0); },
                .set    = [](u16) {},
                .page   = std::move(name),
            };
        };
        std::vector<row_t> pages;
        pages.push_back(page("graphics", u"GRAPHICS", graphics(std::nullopt)));
        if(!legacy)
            pages.push_back(page("enhancements", u"ENHANCEMENTS", enhancements()));
        pages.push_back(page("audio", u"AUDIO", {output(), bass(), treble(), cut_dialogue()}));
        std::vector<row_t> network{gateway()};
        if constexpr(NetworkConfig::direct_capable)
            network.push_back(relay_only());
        pages.push_back(page("network", u"NETWORK", std::move(network)));
        data.bind_extra_rows("profile_edit_select_list", std::move(pages));
    }

    /* PC/CE: our own rows in place of its video screen's, most of which
     * have nothing behind them */
    static constexpr std::string_view video_screen =
        "ui\\shell\\main_menu\\settings_select\\player_setup\\player_profile_edit\\video_settings\\video_settings_screen";
    data.bind_extra_rows("video_options_menu", graphics(std::nullopt), true);
    /* PC/CE: beside video settings, on that screen's layout */
    if constexpr(!std::is_same_v<halo_version, blam::xbox_version_t>)
        if(!legacy)
            data.bind_extra_rows("profile_edit_select_list", {enhancements_page("video_enhancements", video_screen, "video_options_menu")});
    /* The edited profile's, like the map's own control rows */
    auto crouch = [&profile] {
        return row_t{
            .label  = u"CROUCH",
            .values = {u"HOLD", u"TOGGLE"},
            .get    = [&profile] { return profile.edited().controls.crouch; },
            .set    = [&profile](u16 value) { profile.edited().controls.crouch = value; },
        };
    };
    data.bind_extra_rows("advanced_controls_menu", {crouch()});
    data.bind_extra_rows("controls_options_menu", {crouch()});
    std::vector<row_t> network;
    network.push_back(gateway());
    if constexpr(NetworkConfig::direct_capable)
        network.push_back(relay_only());
    data.bind_extra_rows("network_options_menu", std::move(network));
    std::vector<row_t> audio;
    audio.push_back(output());
    audio.push_back(bass());
    audio.push_back(treble());
    audio.push_back(cut_dialogue());
    data.bind_extra_rows("audio_options_menu", std::move(audio));
}

std::string PlayerProfile::chosen_name(libc_types::i32 index) const
{
    std::u16string_view name = at(index).name;
    while(!name.empty() && name.back() == u' ')
        name.remove_suffix(1);
    std::u16string_view stock = name;
    while(!stock.empty() && stock.back() >= u'0' && stock.back() <= u'9')
        stock.remove_suffix(1);
    if(name.empty() || stock == u"Player" || stock == u"Player ")
        return {};
    return to_utf8(std::u16string(name));
}
