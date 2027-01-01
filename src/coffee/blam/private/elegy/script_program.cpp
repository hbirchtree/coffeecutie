#include <blam/common/script_program.h>
#include <blam/elegy/map.h>
#include <blam/elegy/script_opcodes.h>
#include <blam/elegy/structure.h>

#include <bit>
#include <cstring>

namespace blam::hsc {

namespace el = elegy;

static type_t shared_type(el::script_value_type_t type)
{
    using enum el::script_value_type_t;
    /* The language's own types are numbered as Halo 1's */
    if(type <= script)
        return static_cast<type_t>(type);
    switch(type)
    {
    case trigger_volume:
        return type_t::trigger_vol;
    case ai:
        return type_t::ai;
    case object_list:
        return type_t::obj_list;
    case game_difficulty:
        return type_t::game_difficulty;
    case team:
        return type_t::team;
    case object:
    case unit:
    case vehicle:
    case weapon:
    case device:
    case scenery:
    case effect_scenery:
        return type_t::object;
    case object_name:
    case unit_name:
    case vehicle_name:
    case weapon_name:
    case device_name:
    case scenery_name:
    case effect_scenery_name:
        return type_t::object_name;
    default:
        return type_t::any;
    }
}

static i32 literal(el::script_expression_t const& node)
{
    auto const type = static_cast<size_t>(node.value_type.value());
    switch(type < el::script_value_type_sizes.size() ? el::script_value_type_sizes[type] : 4)
    {
    case 1:
        return node.data[0];
    case 2:
        return static_cast<i16>(node.data_u32() >> 16);
    default:
        return static_cast<i32>(node.data_u32());
    }
}

static std::string_view field(std::array<char, 0x20> const& name)
{
    return {name.data(), ::strnlen(name.data(), name.size())};
}

program_source_t script_source(el::map_container const& map, el::scenario_t const& scenario)
{
    program_source_t out;
    out.function_name = [](u16 opcode) {
        return opcode < el::script_function_names.size() ? el::script_function_names[opcode] : std::string_view{};
    };
    auto const strings = scenario.script_strings.span(map.magic());
    auto const nodes   = map.span(scenario.script_expressions);
    out.tokens.resize(nodes.size());
    for(size_t i = 0; i < nodes.size(); i++)
    {
        auto const& node = nodes[i];
        if(node.salt == 0 || node.value_type.value() == el::script_value_type_t::invalid)
            continue;
        std::string_view text;
        if(u32 const at = node.string_address; at < strings.size())
        {
            auto const* start = reinterpret_cast<char const*>(strings.data()) + at;
            text              = {start, ::strnlen(start, strings.size() - at)};
        }
        out.tokens[i] = {
            .salt   = node.salt,
            .opcode = node.opcode,
            .kind   = static_cast<expression_t>(node.flags.value()),
            .type   = shared_type(node.value_type.value()),
            .next   = node.next,
            .child  = node.data_u32(),
            .value  = literal(node),
            .real   = std::bit_cast<f32>(node.data_u32()),
            .text   = text,
        };
    }
    for(auto const& script : map.span(scenario.scripts))
        out.scripts.push_back({
            .name     = field(script.name),
            .schedule = script.type.value() <= el::script_type_t::static_
                            ? static_cast<script_type_t>(script.type.value())
                            : script_type_t::stub,
            .type     = shared_type(script.return_type.value()),
            .root     = script.root,
        });
    for(auto const& global : map.span(scenario.globals))
        out.globals.push_back({.name = field(global.name), .type = shared_type(global.type.value()), .root = global.initializer});
    return out;
}

} // namespace blam::hsc
