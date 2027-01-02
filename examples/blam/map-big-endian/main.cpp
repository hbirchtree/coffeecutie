/* Rewrites a Halo 1 map's tag data big-endian, for hosts that read the blam
 * structs in place, and its sounds for the GameCube's DSP. Runs after
 * MapTranscode: vertices, indices and pixels are left as they are. Needs C++26
 * reflection. */

#include "dsp_sounds.h"

#include <blam/volta/blam_actor.h>
#include <blam/volta/blam_antr.h>
#include <blam/volta/blam_bitm.h>
#include <blam/volta/blam_bsp_structures.h>
#include <blam/volta/blam_collision.h>
#include <blam/volta/blam_effects.h>
#include <blam/volta/blam_font.h>
#include <blam/volta/blam_globals.h>
#include <blam/volta/blam_mod2.h>
#include <blam/volta/blam_particles.h>
#include <blam/volta/blam_physics.h>
#include <blam/volta/blam_recorded_animation.h>
#include <blam/volta/blam_scenario.h>
#include <blam/volta/blam_shaders.h>
#include <blam/volta/blam_sound.h>
#include <blam/volta/blam_stl.h>
#include <blam/volta/blam_ui.h>
#include <blam/volta/blam_unit.h>

#include <coffee/core/CApplication>
#include <fmt/format.h>

#include <cxxabi.h>
#include <fstream>
#include <map>
#include <meta>
#include <set>
#include <typeinfo>
#include <vector>

using namespace blam;
using V = xbox_version_t;

namespace {

std::string type_name(std::type_info const& type)
{
    int  status = 0;
    char* text  = abi::__cxa_demangle(type.name(), nullptr, nullptr, &status);
    std::string out(status == 0 ? text : type.name());
    std::free(text);
    return out;
}

template<typename T>
struct is_reference : std::false_type
{
};
template<typename T, typename Ver, atlas_type_t Type, heap_t Heap>
struct is_reference<reference<T, Ver, Type, Heap>> : std::true_type
{
    static constexpr atlas_type_t atlas = Type;
};
template<typename T>
struct is_std_array : std::false_type
{
};
template<typename T, size_t Num>
struct is_std_array<std::array<T, Num>> : std::true_type
{
};
template<typename T>
struct is_endian_value : std::false_type
{
};
template<typename T, std::endian End>
struct is_endian_value<endian_value<T, End>> : std::true_type
{
};
template<typename T>
struct is_opcode : std::false_type
{
};
template<typename BC>
struct is_opcode<hsc::opcode_layout<BC>> : std::true_type
{
};
template<typename T>
struct is_script_ref : std::false_type
{
};
template<typename BC>
struct is_script_ref<hsc::script_ref<BC>> : std::true_type
{
};

template<typename T>
concept vector_like = std::is_class_v<T> && requires(T v) {
    typename T::value_type;
    T::length();
    v[0];
};

template<typename T>
struct is_vertex : std::false_type
{
};
template<typename F>
struct is_vertex<vert::vertex<F>> : std::true_type
{
};
template<typename F>
struct is_vertex<vert::light_vertex<F>> : std::true_type
{
};
template<typename F>
struct is_vertex<vert::mod2_vertex<F>> : std::true_type
{
};

/* Bytes, data the transcoder already wrote, text sized by its own length, and
 * what the game never reads: editor comments, whose block is stale, and the
 * structure's nodes and pathfinding surfaces, smaller than declared */
template<typename T>
concept opaque = sizeof(T) == 1 || std::is_same_v<T, unicode_var<1>> || std::is_same_v<T, scn::editor_comment> ||
                 std::is_same_v<T, bsp::node> || std::is_same_v<T, bsp::pathfinding_surface> || std::is_same_v<T, vert::face> || std::is_same_v<T, vert::idx_t> ||
                 std::is_same_v<T, vert::compressed> || std::is_same_v<T, vert::uncompressed> ||
                 is_vertex<T>::value;

struct swapper
{
    std::vector<u8>&       out;
    std::vector<u8> const  in;
    map_ptr                magic;
    std::vector<u8>        width; /* of the scalar each byte belongs to */
    std::vector<u16>       owner; /* the type that scalar was found in */
    std::vector<std::string>            owners{""};
    std::map<std::string, u16>          owner_ids;
    std::set<std::pair<size_t, std::type_info const*>> seen;
    std::map<std::string, u32> conflicts, dangling;
    size_t                 fields{0};
    std::string            tag;
    std::type_info const*  context{&typeid(void)}; /* the struct being walked */

    explicit swapper(std::vector<u8>& data) : out(data), in(data), width(data.size()), owner(data.size())
    {
    }

    size_t at(void const* p) const
    {
        return static_cast<size_t>(static_cast<u8 const*>(p) - in.data());
    }

    void swap(void const* p, u32 size, std::type_info const& type)
    {
        size_t const off = at(p);
        if(off + size > in.size())
            return;
        auto const name = tag.substr(0, 4) + ":" + type_name(*context) + "/" + std::to_string(size);
        auto [it, added] = owner_ids.try_emplace(name, static_cast<u16>(owners.size()));
        if(added)
            owners.push_back(name);
        u16  clash = 0;
        for(u32 i = 0; i < size; i++)
        {
            if(width[off + i] != 0 && width[off + i] != size * 16 + i)
                clash = owner[off + i];
            owner[off + i] = it->second;
            width[off + i] = static_cast<u8>(size * 16 + i);
            out[off + i]   = in[off + size - 1 - i];
        }
        if(clash)
            conflicts[owners[clash] + "  THEN  " + name]++;
        fields++;
    }

    template<typename T, typename M>
    void span(semantic::Span<T const> items, M const& heap)
    {
        if(items.empty())
            return;
        if(!seen.insert({at(items.data()), &typeid(T)}).second)
            return;
        for(T const& item : items)
            visit(item, heap);
    }

    template<typename R, typename M>
    void follow(R const& ref, M const& heap)
    {
        using T = typename R::value_type;
        if constexpr(!opaque<T> && !std::is_void_v<T> && !is_script_ref<T>::value)
        {
            if(ref.size() == 0)
                return;
            semantic::Span<T const> items;
            if constexpr(R::heap_v == heap_t::map)
                items = ref.span(magic);
            else if constexpr(R::heap_v == M::heap)
                items = ref.span(heap);
            else
                return;
            if(items.empty())
                dangling[fmt::format("{} in {}", type_name(typeid(T)), tag.substr(0, 4))]++;
            span(items, heap);
        }
    }

    template<typename T, typename M>
    void visit(T const& item, M const& heap)
    {
        /* A padding array of none is no array to the type traits */
        if constexpr(sizeof(T) == 0)
            return;
        else if constexpr(std::is_array_v<T> || is_std_array<T>::value)
        {
            for(auto const& entry : item)
                visit(entry, heap);
        } else if constexpr(std::is_arithmetic_v<T> || std::is_enum_v<T>)
        {
            if constexpr(sizeof(T) > 1)
                swap(&item, sizeof(T), typeid(T));
        } else if constexpr(std::is_same_v<T, bl_tag>)
            swap(&item, sizeof(T), typeid(T));
        else if constexpr(is_endian_value<T>::value)
        {
        } else if constexpr(vector_like<T>)
        {
            using C       = typename T::value_type;
            auto const* c = reinterpret_cast<C const*>(&item);
            for(size_t i = 0; i < sizeof(T) / sizeof(C); i++)
                visit(c[i], heap);
        } else if constexpr(is_reference<T>::value)
        {
            for(size_t i = 0; i < sizeof(T) / 4; i++)
                swap(reinterpret_cast<u32 const*>(&item) + i, 4, typeid(T));
            follow(item, heap);
        } else if constexpr(is_opcode<T>::value)
            opcode(item);
        else if constexpr(std::is_union_v<T>)
        {
            static constexpr auto members = std::define_static_array(
                std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked()));
            visit(item.[:members[0]:], heap);
        } else
        {
            static_assert(std::is_class_v<T>);
            auto const* const outer = std::exchange(context, &typeid(T));
            static constexpr auto bases = std::define_static_array(
                std::meta::bases_of(^^T, std::meta::access_context::unchecked()));
            template for(constexpr auto base : bases)
            {
                using B = typename [:std::meta::type_of(base):];
                visit(static_cast<B const&>(item), heap);
            }
            static constexpr auto members = std::define_static_array(
                std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked()));
            template for(constexpr auto member : members)
            {
                static_assert(!std::meta::is_bit_field(member));
                /* PC's model parts end in a block and a stray word, all words */
                if constexpr(
                    std::is_same_v<T, mod2::part> &&
                    std::is_union_v<typename [:std::meta::type_of(member):]>)
                {
                    auto const* words = &item.vert_count;
                    for(u32 i = 0; i < 4; i++)
                        swap(words + i, 4, typeid(T));
                } else
                    visit(item.[:member:], heap);
            }
            special(item, heap);
            context = outer;
        }
    }

    /* A node's value is as wide as its type says; every other node's is a word */
    template<typename BC>
    void opcode(hsc::opcode_layout<BC> const& op)
    {
        auto const& t = typeid(op);
        swap(&op.index, 2, t);
        swap(&op.param_type, 2, t);
        swap(&op.ret_type, 2, t);
        swap(&op.exp_type, 2, t);
        swap(&op.next_op.ip, 2, t);
        swap(&op.next_op.salt, 2, t);
        swap(&op.data_ptr, 4, t);
        if(op.exp_type == hsc::expression_t::expression)
            switch(op.param_type)
            {
            case hsc::type_t::bool_:
                return;
            case hsc::type_t::short_:
            case hsc::type_t::game_difficulty:
            case hsc::type_t::team:
            case hsc::type_t::ai_def_state:
            case hsc::type_t::actor_type:
            case hsc::type_t::hud_corner:
                swap(&op.shorts[0], 2, t);
                swap(&op.shorts[1], 2, t);
                return;
            default:
                break;
            }
        swap(&op.long_, 4, t);
    }

    template<typename T, typename M>
    void special(T const& item, M const& heap)
    {
        if constexpr(std::is_same_v<T, ui::unicode_string>)
            text(item.data.offset, item.length / 2);
        else if constexpr(std::is_same_v<T, hud_message_text>)
            text(item.text_offset, item.text_size / 2);
        else if constexpr(std::is_same_v<T, mod2::part>)
        {
            if(auto const refs = reference<mod2::xbox_ref>{1, item.vertex_ref_offset}.span(magic); !refs.empty())
                span(refs, heap);
        } else if constexpr(std::is_same_v<T, scn::recorded_animation>)
        {
            auto const stream = item.stream(magic);
            if(!stream.has_value())
                return;
            visit(stream.value().control(), heap);
            visit(stream.value().initial_controller(), heap);
        } else if constexpr(std::is_same_v<T, scn::scenario<V>>)
        {
            if(item.script.script_bytecode_size > sizeof(hsc::script_ref<typename V::bytecode_type>))
                span(item.bytecode(magic), heap);
        }
    }

    void text(u32 offset, u32 count)
    {
        for(char16_t const& c : reference<char16_t>{count, offset}.span(magic))
            swap(&c, 2, typeid(char16_t));
    }

    template<typename T>
    void root(tag_t const& entry)
    {
        if(auto data = entry.template data<T>(magic); data.has_value())
            span(semantic::Span<T const>(data.value(), 1), magic);
    }

    bool visit_tag(tag_t const& entry)
    {
        using c = tag_class_t;
        switch(entry.tag_class())
        {
#define TAG(cls, type)   \
    case c::cls:         \
        root<type>(entry); \
        return true;
            TAG(ustr, ui::unicode_string_list)
            TAG(actv, scn::actor_variant)
            TAG(actr, scn::actor)
            TAG(bitm, bitm::header_t)
            TAG(tagc, tag_collection_t)
            TAG(font, font)
            TAG(snd, sound::sound)
            TAG(lsnd, sound::looping_sound)
            TAG(snde, sound::environment)
            TAG(coll, coll::header)
            TAG(foot, scn::material_effects)
            TAG(trak, scn::camera_track)
            TAG(jpt, scn::damage_effect)
            TAG(matg, globals::globals)
            TAG(antr, antr::header)
            TAG(udlg, scn::unit_dialogue)
            TAG(bipd, scn::biped)
            TAG(vehi, scn::vehicle)
            TAG(scen, scn::object)
            TAG(weap, scn::weapon)
            TAG(eqip, scn::equipment)
            TAG(proj, scn::projectile)
            TAG(mach, scn::machine)
            TAG(ctrl, scn::device_control)
            TAG(lifi, scn::device)
            TAG(ssce, scn::object)
            TAG(garb, scn::item)
            TAG(mode, mod2::header<V>)
            TAG(mod2, mod2::header<V>)
            TAG(phys, phys::header)
            TAG(itmc, scn::item_collection)
            TAG(ant, scn::antenna)
            TAG(flag, scn::flag)
            TAG(dobc, scn::detail_object_collection)
            TAG(fog, scn::fog)
            TAG(sky, scn::skybox)
            TAG(scnr, scn::scenario<V>)
            TAG(schi, shader::shader_chicago<V>)
            TAG(scex, shader::shader_chicago_extended<V>)
            TAG(sgla, shader::shader_glass)
            TAG(smet, shader::shader_meter)
            TAG(swat, shader::shader_water)
            TAG(senv, shader::shader_env)
            TAG(soso, shader::shader_model)
            TAG(spla, shader::shader_plasma)
            TAG(sotr, shader::shader_transparent)
            TAG(pphy, scn::point_physics)
            TAG(part, scn::particle)
            TAG(deca, scn::decal_definition)
            TAG(pctl, scn::particle_system)
            TAG(cont, scn::contrail)
            TAG(effe, scn::effect)
            TAG(ligh, scn::light)
            TAG(mgs2, scn::light_volume)
            TAG(elec, scn::lightning)
            TAG(lens, scn::lens_flare)
            TAG(rain, scn::weather_particle_system)
            TAG(wind, scn::wind)
            TAG(DeLa, ui_element)
            TAG(Soul, ui_item_collection)
            TAG(unhi, unit_hud_interface)
            TAG(grhi, grenade_hud_interface)
            TAG(wphi, weapon_hud_interface)
            TAG(hud, hud_number)
            TAG(hmt, hud_message_text)
            TAG(hudg, hud_globals)
            TAG(vcky, virtual_keyboard)
#undef TAG
        default:
            return false;
        }
    }
};

/* Each run of chunks that plays through without a seam */
void add_sounds(tag_t const& entry, map_ptr const& magic, size_t map_size, std::vector<dsp_sounds::piece_t>& out)
{
    auto data = entry.data<sound::sound>(magic);
    if(!data.has_value() || data.value()->codec != sound::sound::xbox_adpcm)
        return;
    sound::sound const& sound = *data.value();
    for(auto const& range : sound.pitch_ranges_.span(magic))
    {
        auto const        chunks = range.permutations_.span(magic);
        std::vector<bool> follows(chunks.size()), taken(chunks.size());
        for(auto const& chunk : chunks)
            if(chunk.next_permutation_idx >= 0 && size_t(chunk.next_permutation_idx) < chunks.size())
                follows[chunk.next_permutation_idx] = true;
        for(size_t first = 0; first < chunks.size(); first++)
        {
            if(follows[first])
                continue;
            dsp_sounds::piece_t piece{
                .rate     = sound.sample_rate == sound::sound::_22kHz ? 22050u : 44100u,
                .channels = sound.channels == sound::sound::stereo ? 2u : 1u,
            };
            for(size_t i = first; i < chunks.size() && !taken[i]; i = static_cast<size_t>(chunks[i].next_permutation_idx))
            {
                taken[i] = true;
                if(size_t(chunks[i].sample_offset) + chunks[i].sample_size > map_size)
                    break;
                piece.chunks.push_back({chunks[i].sample_offset, chunks[i].sample_size});
            }
            out.push_back(std::move(piece));
        }
    }
}

} // namespace

static int swap_map(int argc, char** argv)
{
    if(argc != 3)
    {
        fmt::print(stderr, "usage: MapBigEndian <transcoded xbox map> <output map, - to only check>\n");
        return 2;
    }
    std::ifstream   file(argv[1], std::ios::binary);
    std::vector<u8> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if(data.size() < sizeof(file_header_t))
    {
        fmt::print(stderr, "cannot read {}\n", argv[1]);
        return 1;
    }
    swapper     work(data);
    auto const& header = *reinterpret_cast<file_header_t const*>(work.in.data());
    if(header.version != version_t::xbox)
    {
        fmt::print(stderr, "not an unpacked Xbox map: version {}\n", static_cast<i32>(header.version));
        return 1;
    }
    auto const& index = tag_index_t<V>::from_header(&header);
    work.magic        = index.get_magic(&header, static_cast<u32>(data.size()));

    std::map<std::string, u32>       untyped;
    std::vector<dsp_sounds::piece_t> sounds;
    tag_t const*               tags = index.tags(&header);
    for(u32 i = 0; i < index.tag_count; i++)
    {
        work.tag = std::string(fourcc_of(tags[i].tag_class()).view()) + " " +
                   std::string(tags[i].to_name().to_string(work.magic));
        work.visit(tags[i], work.magic);
        if(!work.visit_tag(tags[i]))
            untyped[work.tag.substr(0, 4)]++;
        if(tags[i].matches(tag_class_t::snd))
            add_sounds(tags[i], work.magic, data.size(), sounds);
    }
    u32 sections = 0;
    if(auto scenario = index.scenario(&header, work.magic))
        for(bsp::info const& info : (*scenario)->bsp_info.span(work.magic))
        {
            work.tag         = "sbsp";
            auto const heap  = info.bsp_magic(work.magic);
            auto const& section = info.to_bsp(heap);
            work.visit(section, heap);
            work.span(section.to_header().span(heap), heap);
            sections++;
        }
    work.visit(index, work.magic);
    work.visit(header, work.magic);

    fmt::print("{}: {} tags, {} sections, {} fields\n", argv[1], u32(index.tag_count), sections, work.fields);
    for(auto const& [what, num] : untyped)
        fmt::print("  no layout: {} x{}\n", what, num);
    for(auto const& [what, num] : work.conflicts)
        fmt::print("  conflict: {} x{}\n", what, num);
    for(auto const& [what, num] : work.dangling)
        fmt::print("  dangling: {} x{}\n", what, num);

    if(std::string_view(argv[2]) == "-")
        return work.conflicts.empty() ? 0 : 1;

    auto const report = dsp_sounds::transcode(work.in, data, sounds);
    fmt::print(
        "  {} sounds for the DSP, 22 and 44 kHz down to {} Hz at the least, {:.1f} dB, {:.1f} at worst\n", report.pieces,
        report.lowest_rate, report.mean_db, report.worst_db);
    std::ofstream(argv[2], std::ios::binary)
        .write(reinterpret_cast<char const*>(data.data()), static_cast<std::streamsize>(data.size()));
    return 0;
}

COFFEE_APPLICATION_MAIN(swap_map)
