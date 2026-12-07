#pragma once

#include <coffee/components/entity_container.h>
#include <coffee/components/subsystem.h>

#include <array>
#include <optional>
#include <string>

/* What the keyboard seat is typing into chat, for the HUD */
struct ChatState : compo::SubsystemBase
{
    using type = ChatState;

    struct typing_t
    {
        libc_types::u32 seat{0};
        std::string     text;      /*!< UTF-8, written so far */
        std::string     composing; /*!< UTF-8, still in the input method */
        /*! Where the HUD draws its line, in window pixels: left, top,
         *  width, height; for the input method's candidates */
        std::array<libc_types::i32, 4> area{};
    };

    std::optional<typing_t> typing;

    /*! Streamer mode: no chat either way, players shown as "Player N" */
    bool streamer_mode{false};
    /*! On by itself while a streaming program runs, unless turned off */
    bool streamer_auto{true};
    bool capture_seen{false};

    bool streaming() const
    {
        return streamer_mode || (streamer_auto && capture_seen);
    }
};

/* T opens chat for the keyboard's seat in multiplayer, Enter sends it,
 * Escape drops it; typed text, input method compositions included, goes
 * to ChatState and the sent line to the server as a ChatSayEvent */
void alloc_chat_input(compo::EntityContainer& e);
