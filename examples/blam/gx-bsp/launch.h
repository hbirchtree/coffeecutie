#pragma once

/* What BlamGX was started to do, from its arguments: a loader's (Swiss reads
 * them from BlamGX.cli next to the DOL), or our own when the menu relaunches
 * into a map. Relaunching runs it again from memory with new arguments. */

#include <algorithm>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(COFFEE_GEKKO)
#include <gc_dolboot/dolboot.h>
#endif

namespace gx_launch {

enum class mode_t
{
    menu,    // ui.map, pick what to do
    connect, // the server's map, joined through the gateway
    freecam, // a map on its own, no network
};

/*
 * --menu | --connect | --freecam   what to do; the menu if ui.map is there
 * --map NAME                       the map, NAME or NAME.map
 * --server ADDRESS:PORT            the server, over gateway.txt's
 */
struct options_t
{
    std::optional<mode_t> mode;
    std::string           map;
    std::string           server;
    bool                  fps{false}; // the frame rate on screen

    std::vector<std::string> args() const
    {
        std::vector<std::string> out{"BlamGX"};
        if(mode)
            out.push_back(
                *mode == mode_t::menu      ? "--menu"
                : *mode == mode_t::connect ? "--connect"
                                           : "--freecam");
        if(!map.empty())
            out.insert(out.end(), {"--map", map});
        if(!server.empty())
            out.insert(out.end(), {"--server", server});
        if(fps)
            out.push_back("--fps");
        return out;
    }
};

inline std::string map_file(std::string name)
{
    if(name.size() < 4 || name.substr(name.size() - 4) != ".map")
        name += ".map";
    return name;
}

inline options_t parse(int argc, char** argv)
{
    options_t out;
    for(int i = 1; i < argc; i++)
    {
        std::string_view const a = argv[i] ? argv[i] : "";
        bool const             more = i + 1 < argc && argv[i + 1];
        if(a == "--menu")
            out.mode = mode_t::menu;
        else if(a == "--connect")
            out.mode = mode_t::connect;
        else if(a == "--freecam")
            out.mode = mode_t::freecam;
        else if(a == "--map" && more)
            out.map = map_file(argv[++i]);
        else if(a == "--server" && more)
            out.server = argv[++i];
        else if(a == "--fps")
            out.fps = true;
    }
    return out;
}

#if defined(COFFEE_GEKKO)

extern "C" {
extern u8 __bgx_data_start[], __bgx_data_end[]; // data_bounds.ld
extern u8 __app_start[], __bss_end[];
}

inline u32 address(void const* p)
{
    return u32(reinterpret_cast<uintptr_t>(p));
}

/* Where the stub runs from, reserved before the heap can reach it */
inline u8* g_area = nullptr;

inline void reserve()
{
    if(g_area)
        return;
    auto const top = reinterpret_cast<uintptr_t>(SYS_GetArena1Hi());
    g_area = reinterpret_cast<u8*>((top - gc_dolboot::stub_area) & ~uintptr_t(31));
    SYS_SetArena1Hi(g_area);
}

/* The written sections as the program started, before anything ran; the
 * rest of it is never written, so this is all a relaunch puts back */
constexpr u32 snapshot_max = 32 * 1024;
alignas(32) inline u8 g_snapshot[snapshot_max];
inline bool           g_snapshot_taken = false;

/* From __SYS_PreInit: after crt0 cleared the BSS, before libogc starts */
inline void take_snapshot()
{
    u32 const len = u32(__bgx_data_end - __bgx_data_start);
    if(len > snapshot_max)
        return;
    std::memcpy(g_snapshot, __bgx_data_start, len);
    g_snapshot_taken = true;
}

/* Runs this program again from the start with args, from what's in memory.
 * before_run is the last thing before it goes. Returns only if it can't, and
 * says why */
inline char const* relaunch(
    std::vector<std::string> const& args,
    std::function<void()> const&    before_run = {})
{
    if(!g_area)
        return "no room was kept to run it from";
    if(!g_snapshot_taken)
        return "its data outgrew the copy kept of it";
    std::vector<gc_dolboot::job_t> const jobs{
        {address(__bgx_data_start),
         address(g_snapshot),
         u32(__bgx_data_end - __bgx_data_start)}};
    if(before_run)
        before_run();
    gc_dolboot::run(jobs, address(__app_start), address(__bss_end), args, g_area);
}

#endif

} // namespace gx_launch
