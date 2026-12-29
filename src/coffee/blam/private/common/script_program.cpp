#include <blam/common/script_program.h>

#include <algorithm>
#include <array>
#include <map>
#include <unordered_map>

namespace blam::hsc {

using bc::named;

static named core_opcode(std::string_view name)
{
    static constexpr std::array<std::pair<std::string_view, named>, 25> names = {{
        {"begin", named::begin},
        {"begin_random", named::begin_random},
        {"if", named::if_},
        {"cond", named::cond},
        {"set", named::set_},
        {"and", named::and_},
        {"or", named::or_},
        {"+", named::add_},
        {"-", named::sub_},
        {"*", named::mul_},
        {"/", named::div_},
        {"min", named::min_},
        {"max", named::max_},
        {"=", named::equal},
        {"!=", named::nequal},
        {">", named::greater},
        {"<", named::less},
        {">=", named::gequals},
        {"<=", named::lequals},
        {"not", named::not_},
        {"sleep", named::sleep},
        {"sleep_until", named::sleep_until},
        {"wake", named::wake},
        {"random_range", named::random_range},
        {"real_random_range", named::real_random_range},
    }};
    auto const it = std::ranges::find(names, name, &std::pair<std::string_view, named>::first);
    return it != names.end() ? it->second : named::invalid;
}

static bl_string name_field(std::string_view name)
{
    bl_string out{};
    std::copy_n(name.begin(), std::min(name.size(), out.data.size() - 1), out.data.begin());
    return out;
}

program_t link(program_source_t const& source)
{
    program_t out;
    auto const& tokens = source.tokens;

    /* What data_ptr points at has to follow a terminator */
    std::map<std::string, u32, std::less<>> interned;
    out.strings.push_back('\0');
    auto intern = [&](std::string_view text) -> u32 {
        if(text.empty())
            return 0;
        if(auto it = interned.find(text); it != interned.end())
            return it->second;
        u32 const at = static_cast<u32>(out.strings.size());
        out.strings.append(text);
        out.strings.push_back('\0');
        interned.emplace(text, at);
        return at;
    };
    auto index_of = [&](u32 datum) -> u16 {
        u16 const i = static_cast<u16>(datum & 0xFFFF);
        return i < tokens.size() && tokens[i].salt == datum >> 16 && tokens[i].salt != 0 ? i : terminator;
    };

    std::unordered_map<std::string_view, named> natives;
    auto opcode_of = [&](u16 raw) {
        auto const name = source.function_name(raw);
        if(auto const core = core_opcode(name); core != named::invalid)
            return core;
        auto const [it, fresh] = natives.try_emplace(
            name, static_cast<named>(static_cast<i16>(named::first_native) + static_cast<i16>(out.natives.size())));
        if(fresh)
            out.natives.push_back(name);
        return it->second;
    };

    out.nodes.resize(tokens.size() + 1, program_t::node_t::void_());
    /* The name a call starts with is stripped from the shipped maps */
    auto name_head = [&](u32 child, std::string_view name) {
        if(u16 const head = index_of(child); head != terminator)
            out.nodes[head + 1].data_ptr = intern(name);
    };
    for(size_t i = 0; i < tokens.size(); i++)
    {
        auto const& token = tokens[i];
        if(token.salt == 0)
            continue;
        auto& node        = out.nodes[i + 1];
        node.index        = token.salt;
        node.param_type   = token.type;
        node.ret_type     = token.type;
        node.exp_type     = token.kind;
        node.next_op.ip   = index_of(token.next);
        node.next_op.salt = static_cast<u16>(token.next >> 16);
        if(!token.text.empty())
            node.data_ptr = intern(token.text);
        switch(token.kind)
        {
        case expression_t::group:
            node.opcode = opcode_of(token.opcode);
            node.long_  = index_of(token.child);
            break;
        case expression_t::script_ref:
            node.long_ = index_of(token.child);
            break;
        case expression_t::global_ref:
            if(token.opcode & 0x8000 && (token.opcode & 0x7FFFu) < source.globals.size())
                node.data_ptr = intern(source.globals[token.opcode & 0x7FFF].name);
            break;
        case expression_t::param_ref:
            node.long_ = token.value;
            break;
        default:
            if(token.type == type_t::real_)
                node.real = token.real;
            else
                node.long_ = token.value;
            if(token.type == type_t::script && token.value >= 0 &&
               static_cast<size_t>(token.value) < source.scripts.size())
                node.data_ptr = intern(source.scripts[static_cast<size_t>(token.value)].name);
            break;
        }
    }
    for(auto const& token : tokens)
        if(token.salt != 0 && token.kind == expression_t::script_ref && token.opcode < source.scripts.size())
            name_head(token.child, source.scripts[token.opcode].name);

    out.scripts = std::vector<function_declaration>(source.scripts.size());
    for(size_t i = 0; i < source.scripts.size(); i++)
    {
        auto const& from         = source.scripts[i];
        out.scripts[i].name     = name_field(from.name);
        out.scripts[i].schedule = from.schedule;
        out.scripts[i].type     = from.type;
        out.scripts[i].index    = index_of(from.root);
    }
    for(auto const& from : source.globals)
        out.globals.push_back({.name = name_field(from.name), .type = from.type, .index = index_of(from.root)});
    return out;
}

} // namespace blam::hsc
