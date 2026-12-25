#pragma once

#include <array>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <blam/volta/blam_antr.h>
#include <blam/volta/blam_antr_sample.h>
#include <peripherals/typing/vectors/vector_types.h>

#include "types.h"

/* One animation playing on a model instance.
 *
 * Layers compose in array order. The antr tag carries the composition rule on
 * the animation itself (blam::antr::anim_type), so a layer never picks it:
 *   base        - sets the whole pose; base layers average by weight
 *   replacement - overwrites only the nodes it animates
 *   overlay     - adds its frame (a delta from the neutral pose) on top
 */
struct AnimationLayer
{
    blam::antr::header const* graph{nullptr};
    libc_types::u32           animation{0};

    libc_types::f32 time{0.f};   /* seconds since the layer started */
    libc_types::f32 rate{1.f};   /* playback speed */
    libc_types::f32 weight{1.f}; /* 0 silences a layer without clearing it */

    /* Weight the layer fades toward, per second at `fade`; negative = none.
     * A layer that has faded out to 0 is cleared. */
    libc_types::f32 target{-1.f};
    libc_types::f32 fade{0.f};

    /* Aim/look overlays are a yaw x pitch grid of poses, picked by `cell`
     * (fractional column, row) instead of by time. 0 = plays by time. */
    libc_types::u16 grid_columns{0};
    bool            grid_wrap{false}; /* last column blends into the first */
    /* Only touch animated nodes; vehicle base clips aren't bind pose */
    bool animated_only{false};
    typing::vector_types::Vecf2 cell{};

    bool loop{true};
    bool paused{false};
    bool finished{false}; /* a non-looping layer that ran past its last frame */
    bool sync{false};     /* keeps phase with the heaviest synced layer */

    bool active() const
    {
        return graph != nullptr && weight > 0.f;
    }
};

/* Per-instance animation state, present only on entities that animate.
 * Without it a model poses nothing, costs no bone slots, and renders from the
 * bind pose its vertices already hold. */
struct AnimationPlayback
{
    using value_type = AnimationPlayback;
    using type       = compo::alloc::VectorContainer<value_type>;

    /* Fixed roles, in composition order */
    enum slot_t : libc_types::u32
    {
        base_slot     = 0, /* base_slot .. base_slot+base_slots-1 */
        base_slots    = 4,
        action_slot   = 4, /* replacements: melee, reload, custom */
        aim_slot      = 5,
        aim_move_slot = 6,
        overlay_slot  = 7, /* fire, gestures */
        lean_slot     = 8, /* riders: front-back, left-right, up-down */
        talk_slot     = 11,
        emotion_slot  = 12,
        turret_slot   = 13, /* vehicles: where the gunner aims */
        state_slot    = 14, /* a held pose of the object's state: its ammunition */
        object_slot   = 15, /* the graph's object animation, by an object function */
        look_slot     = 16, /* units: the head turned toward `looking` */
        sway_slot     = 17, /* first person: the moving overlay, by the walk */
        fp_sway_slot  = 18, /* first person: the overlays frames, one axis each */
        fp_sway_axes  = 5,
        ping_slot     = 23, /* units: the flinch from a blow */
        max_layers    = 24,
    };

    std::array<AnimationLayer, max_layers> layers{};

    /* The entity's own graph, which names in play requests refer to */
    blam::antr::header const* graph{nullptr};
    /* `pose` is written by its game's loader (Halo 2 devices), left alone here */
    bool posed_elsewhere{false};

    /* The unit (stance) its animations come from, as unit_set_seat picks */
    std::string stance{"stand"};
    /* Units: 1 + the unit weapon slot (evade, dive) of a dodge under way */
    libc_types::u8 dodge{0};

    /* Faces: how open the mouth is (0-1), and the emotion frame shown */
    libc_types::f32 mouth{0.f};
    libc_types::i16 emotion{-1};

    /* A unit's aim and gaze as world directions, zero = along its body;
     * both lapse once `gaze_hold` seconds run out */
    typing::vector_types::Vecf3 aiming{};
    typing::vector_types::Vecf3 looking{};
    libc_types::f32             gaze_hold{0.f};

    void gaze(
        typing::vector_types::Vecf3 const& aim,
        typing::vector_types::Vecf3 const& look,
        libc_types::f32                    hold)
    {
        aiming    = aim;
        looking   = look;
        gaze_hold = hold;
    }

    /* Feet that came down during the last advance (the antr foot frames) */
    enum footstep_t : libc_types::u8
    {
        no_feet    = 0x0,
        left_foot  = 0x1,
        right_foot = 0x2,
    };
    libc_types::u8 footsteps{no_feet};

    /* Sound keys passed during the last advance: graph sound_refs indices */
    struct cue_t
    {
        blam::antr::header const* graph{nullptr};
        libc_types::i16           sound{-1};
    };
    std::array<cue_t, 4> cues{};
    libc_types::u8       cue_count{0};

    /* Seconds past the last tick to draw it at, so it moves between ticks */
    libc_types::f32 lookahead{0.f};

    /* The object's transform undone: a world-relative clip's root is
     * already where the object stands */
    typing::vector_types::Matf4 object_inverse{1.f};

    /* Where this instance's bones landed in its bucket's window, negative if
     * unposed. Scratch owned by DrawListBuilder. */
    libc_types::i32 bone_base{-1};

    /* Last frame's skinning matrices in model space, for bodies whose
     * collision follows the animation; filled only where asked for */
    std::vector<typing::vector_types::Matf4> pose;

    /* Skinning matrices from outside — motion capture, a ragdoll, anything
     * the layers cannot express. Wins over them when long enough. */
    std::vector<typing::vector_types::Matf4> external_pose;

    /* Graph node per model bone, e.g. first-person hands + weapon share one
     * graph. Empty = node i drives bone i. */
    std::vector<libc_types::i16> bone_nodes;

    /* The left hand put on the held weapon's grip: the arm's model bones
     * (upper, fore, hand) and a target riding `anchor`, offset like a
     * HeldObject's. Fades out while an action (reload, melee, throw) plays */
    struct reach_t
    {
        std::array<libc_types::i16, 3> arm{-1, -1, -1};
        libc_types::i16                anchor{-1};
        typing::vector_types::Matf4    target{1};
    };
    std::optional<reach_t> reach;

    /* Starts `animation` from `graph` on `slot`, from the beginning. */
    void play(
        libc_types::u32           slot,
        blam::antr::header const* graph,
        libc_types::u32           animation,
        bool                      loop   = true,
        libc_types::f32           weight = 1.f)
    {
        if(slot >= max_layers)
            return;
        layers[slot] = AnimationLayer{
            .graph     = graph,
            .animation = animation,
            .weight    = weight,
            .loop      = loop,
        };
    }

    /* Fades a base animation toward `weight` over `seconds`, starting it in
     * a free base slot if it is not playing. Several base animations at once
     * blend by weight, e.g. move-front and move-left for a diagonal. */
    AnimationLayer* blend(
        blam::antr::header const* graph,
        libc_types::u32           animation,
        libc_types::f32           weight,
        libc_types::f32           seconds,
        bool                      loop = true)
    {
        AnimationLayer* layer = find_base(graph, animation);
        if(!layer && weight <= 0.f)
            return nullptr;
        if(!layer)
        {
            layer = free_base();
            bool const first = !any_base();
            *layer           = AnimationLayer{
                          .graph     = graph,
                          .animation = animation,
                          .weight    = first || seconds <= 0.f ? weight : 0.f,
                          .loop      = loop,
            };
        }
        layer->target = weight;
        layer->fade   = seconds > 0.f ? 1.f / seconds : 0.f;
        return layer;
    }

    /* Fades every other base animation out while `animation` fades in */
    AnimationLayer* crossfade(
        blam::antr::header const* graph,
        libc_types::u32           animation,
        libc_types::f32           seconds,
        bool                      loop = true)
    {
        fade_out_base(seconds, graph, animation);
        return blend(graph, animation, 1.f, seconds, loop);
    }

    void fade_out_base(
        libc_types::f32           seconds,
        blam::antr::header const* keep_graph = nullptr,
        libc_types::u32           keep       = 0)
    {
        for(libc_types::u32 i = base_slot; i < base_slot + base_slots; i++)
        {
            auto& layer = layers[i];
            if(!layer.graph ||
               (layer.graph == keep_graph && layer.animation == keep))
                continue;
            layer.target = 0.f;
            layer.fade   = seconds > 0.f ? 1.f / seconds : 0.f;
        }
    }

    void stop(libc_types::u32 slot)
    {
        if(slot < max_layers)
            layers[slot] = AnimationLayer{};
    }

    void stop_all()
    {
        layers.fill(AnimationLayer{});
    }

    bool animating() const
    {
        if(!external_pose.empty())
            return true;
        for(auto const& layer : layers)
            if(layer.active())
                return true;
        return false;
    }

  private:
    AnimationLayer* find_base(
        blam::antr::header const* graph, libc_types::u32 animation)
    {
        for(libc_types::u32 i = base_slot; i < base_slot + base_slots; i++)
            if(layers[i].graph == graph && layers[i].animation == animation)
                return &layers[i];
        return nullptr;
    }

    bool any_base() const
    {
        for(libc_types::u32 i = base_slot; i < base_slot + base_slots; i++)
            if(layers[i].active())
                return true;
        return false;
    }

    /* An empty slot, else the faintest one */
    AnimationLayer* free_base()
    {
        AnimationLayer* best = &layers[base_slot];
        for(libc_types::u32 i = base_slot; i < base_slot + base_slots; i++)
        {
            if(!layers[i].graph)
                return &layers[i];
            if(layers[i].weight < best->weight)
                best = &layers[i];
        }
        return best;
    }
};

/* Seconds into a unit's melee swing (holding `weapon`) that the blow lands:
 * its clip's key frame; 0 without one */
inline libc_types::f32 melee_key_time(
    blam::antr::header const& graph, blam::map_ptr const& magic, std::string_view weapon)
{
    using Slot   = blam::antr::unit_weapon::animation_idx_t;
    auto units   = graph.units.data(magic);
    auto anims   = graph.animations.data(magic);
    if(!units.has_value() || !anims.has_value())
        return 0.f;
    for(auto const& unit : units.value())
    {
        if(unit.label.str() != "stand")
            continue;
        auto weapons = unit.weapons.data(magic);
        if(!weapons.has_value() || weapons.value().empty())
            return 0.f;
        auto const* held = &weapons.value()[0];
        for(auto const& candidate : weapons.value())
            if(candidate.name.str() == weapon)
                held = &candidate;
        libc_types::i16 clip = -1;
        if(auto types = held->weapon_types.data(magic); types.has_value())
            for(auto const& type : types.value())
                if(auto refs = type.animations.data(magic);
                   type.label.str() == weapon && refs.has_value() &&
                   refs.value().size() > static_cast<size_t>(blam::antr::weapon_animation_idx_t::melee))
                    clip = refs.value()[static_cast<size_t>(blam::antr::weapon_animation_idx_t::melee)].animation;
        if(auto refs = held->animations.data(magic); clip < 0 && refs.has_value() && refs.value().size() > Slot::melee)
            clip = refs.value()[Slot::melee].animation;
        if(clip < 0 || static_cast<size_t>(clip) >= anims.value().size())
            return 0.f;
        return std::max<libc_types::i16>(anims.value()[clip].key_frame, 0) / 30.f;
    }
    return 0.f;
}

/* The clip a unit (stance) holding a weapon has in a slot; the stance's
 * first weapon stands in for one it lacks, -1 when the graph has none */
inline libc_types::i16 move_clip(
    blam::antr::header const&                 graph,
    blam::antr::unit_weapon::animation_idx_t  slot,
    blam::map_ptr const&                      magic,
    std::string_view                          stance = "stand",
    std::string_view                          weapon = {})
{
    auto units = graph.units.data(magic);
    auto anims = graph.animations.data(magic);
    if(!units.has_value() || !anims.has_value())
        return -1;
    blam::antr::unit const* stand = nullptr;
    for(auto const& unit : units.value())
        if(unit.label.str() == stance)
            stand = &unit;
    if(!stand)
        return -1;
    auto weapons = stand->weapons.data(magic);
    if(!weapons.has_value() || weapons.value().empty())
        return -1;
    auto const* held = &weapons.value()[0];
    for(auto const& candidate : weapons.value())
        if(!weapon.empty() && candidate.name.str() == weapon)
            held = &candidate;
    auto refs = held->animations.data(magic);
    if(!refs.has_value() || static_cast<size_t>(slot) >= refs.value().size())
        return -1;
    libc_types::i16 const index = refs.value()[slot].animation;
    return index >= 0 && static_cast<size_t>(index) < anims.value().size() ? index : -1;
}

/* Ground speed of a move clip of a unit (stance) holding a weapon, from
 * its root motion; 0 when the graph has none */
inline libc_types::f32 move_speed(
    blam::antr::header const&                 graph,
    blam::antr::unit_weapon::animation_idx_t  slot,
    blam::map_ptr const&                      magic,
    std::string_view                          stance = "stand",
    std::string_view                          weapon = {})
{
    auto anims = graph.animations.data(magic);
    libc_types::i16 const index = move_clip(graph, slot, magic, stance, weapon);
    if(index < 0 || !anims.has_value())
        return 0.f;
    auto const& clip   = anims.value()[index];
    libc_types::u32 const stride = clip.frame_info_stride();
    if(!stride)
        return 0.f;
    auto bytes = clip.frame_info.data(magic);
    if(!bytes.has_value())
        return 0.f;
    libc_types::u32 const frames = bytes.value().size() / stride;
    if(frames == 0)
        return 0.f;
    libc_types::f32 moved = 0.f;
    for(libc_types::u32 i = 0; i < frames; i++)
    {
        typing::vector_types::Vecf2 delta;
        std::memcpy(&delta, bytes.value().data() + i * stride, sizeof(delta));
        moved += glm::length(delta);
    }
    return moved * frame_rate(clip) / static_cast<libc_types::f32>(frames);
}
