#include "game/game_types.h"

#include "game/variants.h"
#include "ui/ui_data.h"
#include "ui/ui_profile.h"

#include <magic_enum/magic_enum.hpp>

using libc_types::u16;

void alloc_game_types_provider(compo::EntityContainer& e)
{
    using func_t = blam::ui_element::function_t;

    auto& types   = e.subsystem_cast<GameTypes>();
    auto& profile = e.subsystem_cast<PlayerProfile>();
    auto& data    = e.subsystem_cast<UIDataSource>();
    auto  ok      = [](UIFunctionCall const&) { return ui_result_t::ok; };

    /* The rename keyboard writes game_setting_name; saving takes it from there */
    auto begin = [&types, &profile](gametypes::game_type def, std::optional<u16> slot) {
        types.editing             = std::move(def);
        types.editing_slot        = slot;
        profile.game_setting_name = types.editing.name;
    };
    data.on_function(func_t::create_edit_playlist_profile, [begin](UIFunctionCall const&) {
        begin({.name = u"New game type"}, std::nullopt);
        return ui_result_t::ok;
    });
    /* Saved ones come first in the list; a built-in one seeds a new one */
    data.on_function(func_t::mp_profile_begin_editing, [&e, &types, begin](UIFunctionCall const& call) {
        auto const at = call.selected.value_or(0);
        if(at < types.saved.size())
        {
            begin(types.saved[at], at);
            return ui_result_t::ok;
        }
        auto const builtin = static_cast<u16>(at - types.saved.size());
        auto       name    = builtin < variants::all.size() ? std::u16string(variants::all[builtin].name) : u"";
        if(auto const names = ui_strings(e, "ui\\default_multiplayer_game_setting_names");
           name.empty() && builtin < names.size())
            name = names[builtin];
        begin(gametypes::from_variant(builtin, name.empty() ? u"New game type" : name), std::nullopt);
        return ui_result_t::ok;
    });
    /* The base type picker's items are named for their type */
    data.on_function(func_t::mp_profile_set_game_engine, [&types](UIFunctionCall const& call) {
        using t           = gametypes::game_type_t;
        auto const widget = call.widget ? std::string(call.widget->name.str()) : std::string();
        for(auto type : {t::ctf, t::koth, t::slayer, t::oddball, t::race})
            if(widget.find(magic_enum::enum_name(type)) != std::string::npos)
                types.editing.type = type;
        return ui_result_t::ok;
    });
    auto& setup = e.subsystem_cast<GameSetup>();
    data.on_function(func_t::mp_profile_save_changes, [&types, &profile, &setup](UIFunctionCall const&) {
        if(!profile.game_setting_name.empty())
            types.editing.name = profile.game_setting_name;
        if(types.editing_slot && *types.editing_slot < types.saved.size())
            types.saved[*types.editing_slot] = types.editing;
        else
        {
            types.saved.push_back(types.editing);
            types.editing_slot = static_cast<u16>(types.saved.size() - 1);
        }
        types.save();
        /* The one chosen for the next game plays as edited */
        if(setup.custom == types.editing_slot)
            gametypes::apply(setup, types.editing, *types.editing_slot);
        return ui_result_t::ok;
    });
    /* Only saved ones can go; the confirmation deletes */
    data.on_function(func_t::request_del_playlist_profile, [&types](UIFunctionCall const& call) {
        if(!call.selected || *call.selected >= types.saved.size())
            return ui_result_t::failed;
        types.editing_slot = *call.selected;
        return ui_result_t::ok;
    });
    data.on_function(func_t::final_del_playlist_profile, [&types, &setup](UIFunctionCall const&) {
        if(types.editing_slot && *types.editing_slot < types.saved.size())
        {
            types.saved.erase(types.saved.begin() + *types.editing_slot);
            /* The list's pick stays at the same place */
            auto const at = *types.editing_slot;
            if(setup.custom == at && at < types.saved.size())
                gametypes::apply(setup, types.saved[at], at);
            else if(setup.custom == at)
                variants::apply(setup, static_cast<u16>(at - types.saved.size()));
            else if(setup.custom > at)
                setup.custom = static_cast<u16>(*setup.custom - 1);
        }
        types.editing_slot = std::nullopt;
        types.save();
        return ui_result_t::ok;
    });
    for(auto fn : {
            func_t::mp_profile_end_editing,         func_t::mp_profile_init_game_engine,
            func_t::mp_profile_init_name,           func_t::mp_profile_set_ctf_rules,
            func_t::mp_profile_set_koth_rules,      func_t::mp_profile_set_slayer_rules,
            func_t::mp_profile_set_oddball_rules,   func_t::mp_profile_set_racing_rules,
            func_t::mp_profile_set_player_options,  func_t::mp_profile_set_item_options,
            func_t::mp_profile_set_indicator_opts,  func_t::mp_profile_init_ctf_rules,
            func_t::mp_profile_init_koth_rules,     func_t::mp_profile_init_slayer_rules,
            func_t::mp_profile_init_oddball_rules,  func_t::mp_profile_init_racing_rules,
            func_t::mp_profile_init_player_opts,    func_t::mp_profile_init_item_options,
            func_t::mp_profile_init_indicator_opts, func_t::close_if_not_editing_profile,
            func_t::cancel_profile_delete,
        })
        data.on_function(fn, ok);

    /* Every spinner edits the one being edited */
    for(auto const& spinner : gametypes::spinners)
        data.bind_value(
            spinner.name,
            [&types, name = spinner.name] { return types.editing.value(name); },
            [&types, name = spinner.name](u16 value) { types.editing.values[std::string(name)] = value; });
    data.bind_text("gametype_label", [&profile](std::u16string_view) { return profile.game_setting_name; });
}
