#pragma once

#include <coffee/components/entity_container.h>

/* Server-side bots: players with no seat, played by the AI through the same
 * inputs a seat gives. GameSetup::bots of them join a multiplayer game */
void alloc_bots(compo::EntityContainer& e);

/* Makes or removes bot players to match GameSetup::bots on a host; none off
 * multiplayer maps */
void ensure_bots(compo::EntityContainer& e, bool multiplayer);
