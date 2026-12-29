#pragma once

#include <blam/volta/blam_strings.h>
#include <blam/volta/hsc/bytecode_common_v12.h>

#include <string>
#include <string_view>
#include <vector>

/*! Halo 2 and 3's compiled scripts in the shape Halo 1's are read in, so the
 * same virtual machine runs them. The games' node graphs are alike; opcodes,
 * value types, byte order and what is left of the names differ */
namespace blam::hsc {

struct program_t
{
    using node_t = opcode_layout<bc::named>;

    std::vector<node_t>               nodes;   /*!< A blank one first, as a syntax block's header */
    std::string                       strings; /*!< What nodes' data_ptr point into */
    std::vector<function_declaration> scripts;
    std::vector<global>               globals;
    std::vector<std::string_view>     natives; /*!< Engine functions, from first_native */

    std::string_view native_name(bc::named opcode) const
    {
        auto const i = static_cast<size_t>(opcode) - static_cast<size_t>(bc::named::first_native);
        return i < natives.size() ? natives[i] : std::string_view{};
    }

    string_segment_ref string_ref() const
    {
        return {.data = strings};
    }
};

/*! A game's scripts, read but not yet joined up */
struct program_source_t
{
    struct token_t
    {
        u16              salt{0}; /*!< 0 = a free slot */
        u16              opcode{0};
        expression_t     kind{expression_t::expression};
        type_t           type{type_t::void_};
        u32              next{0xFFFFFFFF};  /*!< Datum of the next argument */
        u32              child{0xFFFFFFFF}; /*!< Calls: datum of the function's name */
        i32              value{0};          /*!< Literals, but for reals */
        f32              real{0.f};
        std::string_view text;
    };

    struct entry_t
    {
        std::string_view name;
        script_type_t    schedule{script_type_t::stub}; /*!< Scripts */
        type_t           type{type_t::void_};
        u32              root{0xFFFFFFFF};
    };

    std::vector<token_t> tokens;
    std::vector<entry_t> scripts;
    std::vector<entry_t> globals;
    std::string_view (*function_name)(u16 opcode){nullptr};
};

program_t link(program_source_t const& source);

} // namespace blam::hsc

namespace blam::dimeter::hsc {
struct syntax_t;
} // namespace blam::dimeter::hsc

namespace blam::elegy {
struct map_container;
struct scenario_t;
} // namespace blam::elegy

namespace blam::hsc {

program_source_t script_source(dimeter::hsc::syntax_t const& syntax);
program_source_t script_source(elegy::map_container const& map, elegy::scenario_t const& scenario);

} // namespace blam::hsc
