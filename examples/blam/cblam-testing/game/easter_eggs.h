#pragma once

#include <coffee/components/entity_container.h>

/* Pictures placed on maps from graphics_data/eggs.json, that play a sound
 * when used or shot. Needs alloc_renderer()'s RenderHooks; the sound plays
 * only when the audio system was allocated */
void alloc_easter_eggs(compo::EntityContainer& e, bool with_audio);
