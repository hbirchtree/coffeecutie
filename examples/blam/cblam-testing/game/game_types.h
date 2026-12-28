#pragma once

#include "ui/ui_game_setup.h"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/* Custom game types as the Xbox editor makes them: a base type and the
 * choice of each of its spinners, kept in gametypes.json */
namespace gametypes {

using game_type_t = GameSetup::game_type_t;

/* An editor spinner: its widget's tag name and default choice */
struct spinner_t
{
    std::string_view           name;
    libc_types::u16            fallback;
    bool                       played; /*!< false: stored, but the game ignores it */
    std::optional<game_type_t> type{}; /*!< Only that type's games have it; none for all */
};

extern std::vector<spinner_t> const spinners;

struct game_type
{
    std::u16string                                    name;
    game_type_t                                       type{game_type_t::slayer};
    std::map<std::string, libc_types::u16, std::less<>> values; /*!< Spinner name -> choice */

    libc_types::u16 value(std::string_view spinner) const;
};

/* A built-in variant's spinners, as variants::all has them */
game_type from_variant(libc_types::u16 index, std::u16string name);

/* Sets the game up as a saved one, `index` into GameTypes::saved */
void apply(GameSetup& setup, game_type const& def, libc_types::u16 index);

/* Spinners off their default that its games don't play yet */
std::vector<std::string_view> not_played(game_type const& def);

/* Its base type and limit, for the game type list */
std::u16string description(game_type const& def);

} // namespace gametypes

struct GameTypes : compo::SubsystemBase
{
    using type = GameTypes;

    std::vector<gametypes::game_type> saved;
    gametypes::game_type              editing;
    std::optional<libc_types::u16>    editing_slot; /*!< Into saved; none for a new one */

    /* gametypes.json, beside profiles.json */
    void load();
    void save() const;

    bool main_thread_only() const override
    {
        return true;
    }

    std::string_view subsystem_name() const override
    {
        return "GameTypes";
    }
};

/* Registers GameTypes and loads the saved ones */
void alloc_game_types(compo::EntityContainer& e);

/* The Xbox game type editor's hooks, in ui/ui_game_types.cpp; after alloc_game_setup_provider */
void alloc_game_types_provider(compo::EntityContainer& e);
