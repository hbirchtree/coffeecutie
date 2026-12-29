#include <blam/common/script_program.h>
#include <blam/dimeter/script.h>

namespace blam::hsc {

namespace dh = dimeter::hsc;

static type_t shared_type(dh::value_type_t type)
{
    using enum dh::value_type_t;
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
        return type_t::object;
    case object_name:
    case unit_name:
    case vehicle_name:
    case weapon_name:
    case device_name:
    case scenery_name:
        return type_t::object_name;
    default:
        return type_t::any;
    }
}

static i32 literal(dh::expression_t const& node)
{
    auto const type = static_cast<size_t>(node.value_type());
    switch(type < dh::value_type_sizes.size() ? dh::value_type_sizes[type] : 4)
    {
    case 1:
        return node.data[0];
    case 2:
        return node.data_i16();
    default:
        return static_cast<i32>(node.data_u32());
    }
}

program_source_t script_source(dh::syntax_t const& syntax)
{
    program_source_t out;
    out.function_name = [](u16 opcode) { return dh::to_string(static_cast<dh::bc::v8>(opcode)); };
    out.tokens.resize(syntax.nodes.size());
    for(size_t i = 0; i < syntax.nodes.size(); i++)
    {
        auto const& node = syntax.nodes[i];
        if(node.salt() == 0 || node.value_type() == dh::value_type_t::invalid)
            continue;
        out.tokens[i] = {
            .salt   = node.salt(),
            .opcode = node.opcode(),
            .kind   = static_cast<expression_t>(node.type()),
            .type   = shared_type(node.value_type()),
            .next   = from_le(node.next.raw),
            .child  = node.data_u32(),
            .value  = literal(node),
            .real   = node.data_f32(),
            .text   = syntax.string(node),
        };
    }
    for(auto const& script : syntax.scripts)
        out.scripts.push_back({
            .name     = script.name.str(),
            .schedule = script.type() <= dh::script_type_t::static_ ? static_cast<script_type_t>(script.type())
                                                                    : script_type_t::stub,
            .type     = shared_type(script.return_type()),
            .root     = from_le(script.root.raw),
        });
    for(auto const& global : syntax.globals)
        out.globals.push_back({
            .name = global.name.str(),
            .type = shared_type(global.type()),
            .root = from_le(global.initializer.raw),
        });
    return out;
}

} // namespace blam::hsc
