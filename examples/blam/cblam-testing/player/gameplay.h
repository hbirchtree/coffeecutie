#pragma once

#include "components.h"

#include <coffee/components/entity_container.h>

/* Gameplay acting on players' input intents: forge grabbing, getting in
 * and out of vehicles, riding along in them. Runs after physics. */
void alloc_gameplay(compo::EntityContainer& e);

/*! The unit other than a player in a vehicle's seat, 0 for none */
template<typename Proxy>
libc_types::u64 seated_npc(Proxy& p, libc_types::u64 vehicle, libc_types::i16 seat)
{
    for(auto unit : p.template select<ObjectPhysics>())
        if(auto const& body = unit.template get<ObjectPhysics>();
           body.seated && body.seated_in == vehicle && body.seat == seat &&
           !p.template get<PlayerInfo>(unit.id()))
            return unit.id();
    return 0;
}
