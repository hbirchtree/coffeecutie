#pragma once

#include <coffee/components/entity_container.h>

#include <peripherals/typing/vectors/glm_vector_types.h>

#include <string>

/*! Theater films: a disk checkpoint, the seed and every tick's pad states
 *  from it on, kept in <config>/films/<map>-<time>/ as a dummy plug that
 *  plays the game back from the checkpoint */
namespace film {

/*! `record` starts a film once the map has loaded */
void alloc_film_recorder(compo::EntityContainer& e, bool record);

/*! Plays the film at `path` (its folder or film.json) */
void alloc_film_player(compo::EntityContainer& e, std::string const& path);

/*! Starts a film, ends the one being recorded, or holds the one playing still */
void toggle(compo::EntityContainer& e);

/*! Watching a film: F6 flies a free camera, WASD, space and C, the mouse to look */
void free_camera_key(compo::EntityContainer& e, libc_types::u32 key, bool down);
void free_camera_look(typing::vector_types::Vecf2 const& delta);

/*! The plug file of a film given as its folder or the file itself */
std::string plug_of(std::string const& path);

} // namespace film
