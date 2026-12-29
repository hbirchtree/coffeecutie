#include <limits>
#include "player/player_controller.h"
#include "ticks.h"

#include <coffee/comp_app/app_events.h>
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
#include <coffee/comp_app/bundle.h>
#include <coffee/comp_app/dummy_plug.h>
#endif
#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>
#include <coffee/core/Scene>
#include <coffee/core/debug/formatting.h>
#include <coffee/core/input/standard_input_handlers.h>
#include <coffee/core/types/input/keymap_latin1.h>

#include <blam/volta/blam_unit.h>

#include <algorithm>
#include <set>
#include <array>
#include <chrono>
#include <cmath>
#include <map>
#include <utility>

using namespace Coffee;
using namespace std::chrono_literals;

struct PlayerController
    : compo::RestrictedSubsystem<PlayerController, PlayerControllerManifest>
{
    using type  = PlayerController;
    using Proxy = compo::proxy_of<PlayerControllerManifest>;

    /* A press this long before landing still jumps on landing */
    static constexpr duration jump_buffer = 150ms;
    /* A press this long after stepping off an edge still jumps */
    static constexpr duration coyote_time = 100ms;
    /* The dead's camera backs this far off over this long, rising a little */
    static constexpr f32 death_distance  = 2.5f; /* wu */
    static constexpr f32 orbit_distance  = 2.5f; /* wu behind who a spectator watches */
    static constexpr f32 death_pull_time = 1.5f; /* s */
    static constexpr f32 death_rise      = .5f;
    static constexpr f32 death_wall_gap  = .2f;  /* wu */
    static constexpr f32 spectate_after  = 1.f;  /* s dead before the body may be left */
    /* Re-arms a jump the ground probe never saw leave the ground */
    static constexpr duration jump_cooldown   = 300ms;
    static constexpr i16      trigger_pressed = 8192;
    /* The sensitivity spinner's default, as shown: the stick's base speed */
    static constexpr f32 default_sensitivity = 3.f;

    /* What a seat's movement goes to */
    enum class seat_t
    {
        freecam,
        body,
        vehicle,
    };

    struct jump_t
    {
        time_point buffered_until{};
        time_point last_grounded{};
        time_point jumped_at{};
        bool       pending{false}; /*!< intent.jump seen, deadline set */
        bool airborne_seen{true};  /*!< Off the ground since the last jump */
    };

    struct zoom_t
    {
        f32                fov{0.f}; /*!< Unzoomed, while zoomed */
        f32                shown{1.f}; /*!< Magnification on screen, easing to the scope's */
        blam::tag_t const* weapon{nullptr};
        libc_types::u32    unzooms{0}; /*!< CinematicState::unzooms last acted on */
    };

    /* Seconds a menu's left and right have been held */
    struct menu_held_t
    {
        f32 left{0.f}, right{0.f};
    };

    struct menu_pad_t
    {
        debounced_button_t accept, back, option, option_2, copy, pick_map;
        debounced_button_t up, down, left, right;
        menu_held_t        held;
    };

    PlayerController()
    {
        /* After event pumps, before UI and physics */
        this->priority = 800;
    }

    void start_restricted(Proxy& p, time_point const& t)
    {
        duration const dt          = frame_delta(t);
        m_frame_dt                 = std::chrono::duration<f32>(dt).count();
        auto const [ticks, tick_dt] = ticks_elapsed(p);
        /* Plugs and recordings read sticks by the tick, so input replays
         * the same at any frame rate; a recording at the 8 bits it keeps */
        bool const recording = record_input && *record_input;
        bool const by_tick   = recording || (plug_enabled && *plug_enabled);
        auto*          mouse        = p.service<comp_app::MouseInput>();
        auto*          controllers = p.service<comp_app::ControllerInput>();
        auto&          ui          = p.subsystem<UIEventBus>();
        auto&          physics     = p.subsystem<PhysicsBus>();
        auto&          render      = p.subsystem<RenderingParameters>();
        m_remote_queue->poll();
        if(std::exchange(m_menu_left, false))
            pause_for_menus(p);

        /* A cutscene's single view covers the whole window */
        auto const cutscene = cutscene_seat(p, p.template subsystem<CinematicState>().playing);
        auto const& profiles = p.template subsystem<PlayerProfile>();
        auto&       lobby    = p.template subsystem<LocalLobby>();
        if(lobby.keyboard_apart && !lobby.keyboard_joined())
        {
            u32 const pads = controllers ? controllers->count() : 0;
            lobby.keyboard_slot =
                pads > 0 && pads < lobby.joined.size() ? std::optional{pads} : std::nullopt;
        }
        m_keys_apart = lobby.keyboard_apart && lobby.keyboard_slot &&
                       p.template subsystem<GameState>().kind == GameState::kind_t::none;
        for(auto player : p.select<PlayerCamera, PlayerInfo>())
        {
            auto [cam, info] = player.components();
            if(f32 const aspect = cutscene ? cam.screen_aspect : cam.split_aspect; aspect > 0.f)
                cam.camera.aspect = aspect;
            /* The seat's profile decides how its stick looks */
            if(!info.is_remote())
            {
                auto const&          profile  = profiles.at(lobby.profile_of(
                    lobby.slot_of(cam.keyboard.enabled, cam.controller.index, info.seat_idx)));
                auto const&          controls = profile.controls;
                if(!info.bot)
                    info.color = profile.color;
                ControllerOpts const base{};
                f32                  scale = static_cast<f32>(controls.sensitivity + 1) / default_sensitivity;
                if(auto const* status = p.template get<BipedStatus>(player.id()))
                    scale *= status->turn_scale();
                cam.controller.opts.sens.look.x = base.sens.look.x * scale;
                cam.controller.opts.sens.look.y = base.sens.look.y * scale * (controls.invert_look == 0 ? 1.f : -1.f);
                if(auto* input = p.template get<PlayerInput>(player.id()))
                {
                    input->crouch_toggle = controls.crouch != 0;
                    input->stick_layout  = static_cast<PlayerInput::stick_layout_t>(controls.sticks);
                    input->button_layout = static_cast<PlayerInput::button_layout_t>(controls.buttons);
                    input->mouse_speed   = PlayerInput{}.mouse_speed * scale;
                }
            }
        }
        /* Each bot wears a colour no one else does, where the palette has one */
        {
            std::set<u16>          worn;
            std::vector<PlayerInfo*> bots;
            for(auto player : p.select<PlayerInfo>())
            {
                auto& info = player.get<PlayerInfo>();
                if(info.bot)
                    bots.push_back(&info);
                else if(info.color != PlayerInfo::none_color)
                    worn.insert(info.color);
            }
            std::sort(bots.begin(), bots.end(), [](auto a, auto b) { return a->player_idx < b->player_idx; });
            u16 const count = static_cast<u16>(PlayerProfile::colors.size());
            for(auto* bot : bots)
            {
                u16 pick = static_cast<u16>((bot->player_idx - PlayerInfo::bot_idx_base) % count);
                for(u16 i = 0; i < count && worn.contains(pick); i++)
                    pick = (pick + 1) % count;
                bot->color = pick;
                worn.insert(pick);
            }
        }
        resume_view(p);
        std::optional<PostgameChoiceEvent> postgame;
        for(auto player : p.select<
                          PlayerCamera,
                          PlayerInput,
                          PlayerInfo,
                          NetworkInfo,
                          Model>())
        {
            auto [cam, input, info, net, model] = player.components();
            bool const flies = !info.mode.physics || cam.spectating;
            if(info.permissions.camera)
            {
                sample(
                    input,
                    cam,
                    controllers,
                    by_tick ? tick_dt : dt,
                    info.mode.physics,
                    recording,
                    info.offered.weapon != 0,
                    m_keys_apart);
                if(by_tick && controllers && cam.controller.index)
                    look_past_tick(p, player.id(), input, cam, *controllers, recording);
                /* Freecam's step is for one reference frame: as many as time
                 * has passed, or by the tick, drawn on past the last one */
                if(!by_tick && flies)
                    input.movement *= std::chrono::duration<f32>(dt).count() /
                                      std::chrono::duration<f32>(freecam_reference).count();
                else if(flies)
                {
                    Vecf3 const past = input.movement * freecam_steps_per_tick *
                                       p.template subsystem<TickClock>().alpha();
                    input.movement = input.movement * freecam_steps_per_tick * static_cast<f32>(ticks) +
                                     past - std::exchange(m_freecam_past[player.id()], past);
                }
                /* What the ticks this frame played, for a recording */
                if(ticks > 0 && recording && controllers && cam.controller.index &&
                   !info.is_remote())
                {
                    auto const state = pad_state(*controllers, *cam.controller.index, true);
                    std::array<libc_types::i16, 6> axes{};
                    for(size_t a = 0; a < axes.size(); a++)
                        axes[a] = state.axes.d[a];
                    (*record_input)(
                        p.template subsystem<TickClock>().simulated() - ticks + 1,
                        *cam.controller.index,
                        state.buttons.d,
                        axes);
                }
                if(input.driven)
                    input.intent = *input.driven;
                if(info.is_remote() && info.mode.simulated)
                    take_remote_input(player.id(), input, cam);
                else if(info.is_remote())
                    take_remote_swap(player.id(), input);
                /* Scripts take the controls away; looking around stays
                 * unless a cutscene has the camera */
                auto const& cinematic = p.template subsystem<CinematicState>();
                if(!info.is_remote() && input.input_mode == PlayerInput::input_mode_t::game)
                {
                    if(!cinematic.input)
                    {
                        input.movement = {};
                        input.intent   = {};
                    }
                    if((!cinematic.input && cam.cinematic && !cam.cinematic->theater) || !cinematic.camera_control)
                        input.look_delta = {};
                    if(cinematic.invert_pitch && info.player_idx == 0)
                        input.look_delta.y = -input.look_delta.y;
                }
                /* The dead wait to come back, and nobody plays on once the
                 * game is over */
                bool const over = p.template subsystem<GameState>().shows_results();
                /* The carnage report's A and B, once, from any seat here;
                 * only the host picks the next game */
                bool const pick = input.accept && p.template subsystem<NetworkState>().client_state ==
                                                      NetworkState::ClientState::None;
                if(!over)
                    m_postgame_sent = false;
                else if(!info.is_remote() && !m_postgame_sent && (pick || input.back || input.cancel))
                {
                    m_postgame_sent = true;
                    postgame        = PostgameChoiceEvent{.pick_game = pick};
                }
                if(auto const* status = p.template get<BipedStatus>(player.id());
                   ((status && status->dead) || over) && info.mode.physics)
                {
                    if(!over && info.is_local_seat())
                        spectate(p, player.id(), input, cam);
                    input.movement = {};
                    input.intent   = {};
                }
                if(!info.is_remote())
                    zoom(p, player.id(), input, cam, info, std::chrono::duration<f32>(dt).count());
                clamp_pitch(input, cam, info);
                if(!info.is_remote())
                    m_look[player.id()] += input.look_delta;
                route(
                    p,
                    player.id(),
                    input,
                    cam,
                    info,
                    net,
                    ui,
                    physics,
                    render,
                    t);
                input.frame_end();
            }
            /* The dead lie where they fell, watched from further and further
             * back as the camera pulls away from them */
            auto const* status = p.template get<BipedStatus>(player.id());
            bool const  dead   = status && status->dead && info.mode.physics && !info.is_remote();
            cam.view_offset    = dead ? death_view(p, player.id(), cam, dt) : Vecf3{};
            if(!dead)
            {
                m_dead_for.erase(player.id());
                cam.spectating.reset();
            } else if(cam.spectating)
                cam.view_offset = {};
            /* A remote player's crouch comes with its camera */
            if(!info.is_remote())
                ease_crouch(cam, info, info.crouched && seat_of(info) == seat_t::body, dt);
            update_camera(cam);
            if(info.riding.vehicle == 0 && !dead)
                place_biped(cam, info, model);
            /* A corpse goes where its body falls or is thrown, facing as it died */
            else if(info.riding.vehicle == 0)
            {
                model.position = cam.camera.position - Vecf3{0, 0, info.eye_height()};
                model.update_matrix();
            }
        }
        for(auto ent : p.select<Attachment, Model>())
        {
            auto [attachment, model] = ent.components();
            if(auto const* cam = p.get<PlayerCamera>(attachment.parent))
                place_first_person(*cam, cam->camera.position, attachment, model);
        }
        menu_pads(p, controllers, ui, render);
        tick_inputs(p);
        /* Leaving takes players away, so not while going through them */
        if(postgame)
        {
            GameEvent ev{.type = GameEvent::PostgameChoice};
            p.subsystem<GameEventBus>().inject(ev, &*postgame);
        }
    }

    /* Each tick's input from what the frame sampled: held state repeats,
     * look is shared out over the ticks it spans */
    void tick_inputs(Proxy& p)
    {
        /* A swap is the server's to make: the press waits for a tick to carry it */
        for(auto player : p.select<PlayerCamera, PlayerInput, PlayerInfo>())
            if(auto [cam, input, info] = player.components(); !info.is_remote() && input.intent.swap)
                m_presses[player.id()] |= InputIntent::swap;
        auto const ticks = m_ticks->take();
        if(ticks.empty())
            return;
        auto& game = p.subsystem<GameEventBus>();
        for(auto player : p.select<PlayerCamera, PlayerInput, PlayerInfo>())
        {
            auto [cam, input, info] = player.components();
            if(info.is_remote() || !(cam.is_active() || info.bot))
                continue;
            auto const& intent  = input.intent;
            InputIntent intents = std::exchange(m_presses[player.id()], InputIntent::none);
            for(auto [held, what] : {std::pair{intent.fire, InputIntent::fire},
                                     std::pair{intent.grab, InputIntent::grab},
                                     std::pair{intent.use, InputIntent::use},
                                     std::pair{intent.jump, InputIntent::jump},
                                     std::pair{intent.crouch, InputIntent::crouch}})
                if(held)
                    intents |= what;
            /* The tick plays the view it stepped to, not what is drawn past it */
            auto       ticked = cam.camera;
            if(auto const past = m_past_tick_applied.find(player.id()); past != m_past_tick_applied.end())
                cam.camera_.rotate(ticked, -past->second.x, -past->second.y);
            Vecf2 const look = std::exchange(m_look[player.id()], Vecf2{}) /
                               static_cast<f32>(ticks.size());
            for(auto const& tick : ticks)
            {
                GameEvent            ev{.type = GameEvent::PlayerTickInput};
                PlayerTickInputEvent data{
                    .player     = player.id(),
                    .player_idx = info.player_idx,
                    .tick       = tick.tick,
                    .move       = intent.move,
                    .look       = look,
                    .view       = ticked.rotation,
                    .intents    = intents,
                    .resync     = tick.resync,
                };
                game.inject(ev, &data);
            }
        }
    }

    /* The ticks simulated since the last frame, and as time */
    std::pair<libc_types::u64, duration> ticks_elapsed(Proxy& p)
    {
        auto const  tick = p.template subsystem<TickClock>().simulated();
        auto const  last = std::exchange(m_last_tick, tick);
        libc_types::u64 const n = last && tick > *last ? tick - *last : 0;
        return {
            n,
            std::chrono::duration_cast<duration>(
                std::chrono::microseconds(static_cast<libc_types::i64>(n) * TickClock::tick_us))};
    }

    /* A pad's state, at the 8 bits an axis a recording keeps if asked, so a
     * live run and its replay read the same sticks */
    static Coffee::Input::CIControllerState pad_state(
        comp_app::interfaces::ControllerInput const& controllers, libc_types::u32 index, bool coarse)
    {
        auto state = controllers.state(index);
        if(coarse)
            for(auto& axis : state.axes.d)
                axis = static_cast<i16>(std::clamp(std::lround(axis / 258.f), -127l, 127l) * 258);
        return state;
    }

    /* Ticks decide how far the stick has turned the view; frames between
     * them draw it on by how far the clock is past the last, taken back
     * again as the next tick lands, so looking stays smooth */
    void look_past_tick(
        Proxy&                                       p,
        u64                                          id,
        PlayerInput&                                 input,
        PlayerCamera const&                          cam,
        comp_app::interfaces::ControllerInput const& controllers,
        bool                                         coarse)
    {
        Vecf2 past{};
        Vecf3 unused_move{};
        f32   unused_accel = 0.f;
        controller_sample_input(
            past,
            unused_move,
            unused_accel,
            cam.controller.opts,
            pad_state(controllers, *cam.controller.index, coarse),
            std::chrono::duration_cast<duration>(std::chrono::microseconds(static_cast<libc_types::i64>(
                p.template subsystem<TickClock>().alpha() * TickClock::tick_us))));
        input.look_delta += past - std::exchange(m_past_tick[id], past);
        m_past_tick_applied[id] = past;
    }

    duration frame_delta(time_point const& t)
    {
        auto dt = std::chrono::duration_cast<duration>(
            t - std::exchange(m_last_time, t));
        /* The first frame, and a stall: one frame's worth, not the gap */
        if(dt <= duration::zero() || dt > 1s)
            dt = 16ms;
        return dt;
    }

    /* The pad as the default layout reads it, from the profile's layouts */
    static CIControllerState laid_out(CIControllerState in, PlayerInput const& input)
    {
        using sticks_t  = PlayerInput::stick_layout_t;
        using buttons_t = PlayerInput::button_layout_t;
        CIControllerState out = in;
        auto&             a   = out.axes.e;
        auto const&       raw = in.axes.e;
        switch(input.stick_layout)
        {
        case sticks_t::southpaw:
            a.l_x = raw.r_x, a.l_y = raw.r_y, a.r_x = raw.l_x, a.r_y = raw.l_y;
            break;
        case sticks_t::legacy:
            a.l_x = raw.r_x, a.r_x = raw.l_x;
            break;
        case sticks_t::legacy_southpaw:
            a.l_y = raw.r_y, a.r_y = raw.l_y;
            break;
        case sticks_t::one_stick:
            a.l_x = raw.r_x, a.r_x = raw.l_x;
            a.l_y = in.buttons.e.b_l ? 0 : raw.l_y;
            a.r_y = in.buttons.e.b_l ? raw.l_y : raw.r_y;
            break;
        default:
            break;
        }
        auto&       b       = out.buttons.e;
        auto const& pressed = in.buttons.e;
        auto const  trigger = [](bool on) { return on ? std::numeric_limits<i16>::max() : i16{0}; };
        bool const  lt      = raw.t_l > trigger_pressed;
        switch(input.button_layout)
        {
        case buttons_t::southpaw:
            a.t_l = raw.t_r, a.t_r = raw.t_l;
            break;
        case buttons_t::jumpy:
            b.a = lt, a.t_l = trigger(pressed.a);
            break;
        case buttons_t::boxer:
            a.t_l = trigger(pressed.b), b.b = lt;
            break;
        case buttons_t::green_thumb:
            b.s_r = pressed.b, b.b = pressed.s_r;
            break;
        case buttons_t::bumper_jumper:
            b.a      = pressed.b_l;
            b.b      = pressed.b_r;
            b.x      = pressed.b || pressed.x;
            b.p_left = pressed.a || pressed.p_left;
            break;
        default:
            break;
        }
        return out;
    }

    /* Local devices into the seat's input. Buttons are read in every mode
     * so a held one doesn't re-press after a mode change */
    static void sample(
        PlayerInput&                           input,
        PlayerCamera const&                    cam,
        comp_app::interfaces::ControllerInput* controllers,
        duration const&                        dt,
        bool                                   physics,
        bool                                   coarse,
        bool                                   weapon_offered,
        bool                                   keys_apart)
    {
        using namespace Coffee::Input;
        bool const pad      = controllers && cam.controller.index.has_value();
        bool const in_menu =
            input.input_mode == PlayerInput::input_mode_t::menu;
        bool const keyboard = cam.keyboard.enabled && !(in_menu && keys_apart);
        CIControllerState const as_labelled =
            pad ? pad_state(*controllers, *cam.controller.index, coarse) : CIControllerState{};
        CIControllerState const state = pad && !in_menu ? laid_out(as_labelled, input) : as_labelled;
        auto const& b   = state.buttons.e;
        auto        key = [&input](u16 k) {
            return StandardCamera::has_key(input.keys, k);
        };
        auto axis = [&cam](i16 raw) {
            return std::abs(raw) > cam.controller.opts.deadzone
                       ? convert_i16_f(raw)
                       : 0.f;
        };
        /* The keys are chat's while it is typed into */
        if(input.input_mode == PlayerInput::input_mode_t::chat)
        {
            auto& intent    = input.intent;
            input.movement  = {};
            intent.move     = {};
            intent.throttle = intent.steer = 0.f;
            intent.use = intent.grab = intent.jump = intent.fire = intent.fire2 = false;
            intent.swap = intent.reload = false;
            intent.grenade = intent.grenade_switch = intent.melee = false;
            intent.zoom = intent.crouch = false;
            intent.forge_turn = {};
            intent.forge_grow = 0.f;
            return;
        }

        /* Looking takes the time passed; freecam's step and boost are what
         * they would be at the reference rate, scaled by time when moved */
        /* Forge, LB held: the right stick and d-pad work the carried object */
        bool const forge_edit = pad && !physics && !in_menu && b.b_l;
        if(pad)
        {
            Vecf3 no_move{};
            f32   no_accel = 0.f;
            Vecf2 no_look{};
            CIControllerState look_state = state;
            if(forge_edit)
                look_state.axes.e.r_x = look_state.axes.e.r_y = 0;
            controller_sample_input(
                input.look_delta, no_move, no_accel, cam.controller.opts, look_state, dt);
            controller_sample_input(
                no_look, input.movement, input.accel, cam.controller.opts, state, freecam_reference);
        }
        if(keyboard)
            StandardCamera::sample_keys(
                input.keys, cam.camera_opts, input.movement, input.accel, freecam_reference);

        if(pad)
        {
            input.start |= b.start;
            /* Prompts name A and B, whatever the layout plays with */
            input.accept |= as_labelled.buttons.e.a;
            input.cancel |= !in_menu && as_labelled.buttons.e.b;
            input.option |= b.y;
            input.option_2 |= b.x;
            input.copy |= b.b_l;
            input.pick_map |= b.b_r;
            input.up |= b.p_up && !forge_edit;
            input.down |= b.p_down && !forge_edit;
            input.left |= b.p_left && !forge_edit;
            input.right |= b.p_right && !forge_edit;
            input.jump |= b.a;
            input.swap |= b.y;
            if(b.x && input.use_held <= 0.f)
                input.use_may_swap = weapon_offered;
            bool const tapped =
                !b.x && input.use_held > 0.f &&
                input.use_held < PlayerInput::swap_hold_ticks * TickClock::tick_seconds;
            input.reload |= input.use_may_swap ? tapped : b.x;
            input.use_held = b.x ? input.use_held + std::chrono::duration<f32>(dt).count() : 0.f;
            input.grenade |= state.axes.e.t_l > trigger_pressed;
            input.grenade_switch |= b.p_left;
            input.flashlight |= b.p_right;
            input.zoom |= b.s_r;
            /* B strikes in play and backs out of menus; back also toggles
             * freecam */
            input.back |= b.back || (in_menu && b.b);
            input.melee |= !in_menu && b.b;
        }
        if(keyboard)
        {
            input.start |= key(CK_F2);
            /* Android's keyboards send Enter as a newline */
            input.accept |= key(CK_EnterCR) || key(CK_EnterNL) || key(CK_KP_Enter);
            input.up |= key(CK_Up);
            input.down |= key(CK_Down);
            input.left |= key(CK_Left);
            input.right |= key(CK_Right);
            input.jump |= key(CK_Space);
            input.swap |= key(CK_HTab);
            input.option |= key(CK_HTab);
            input.copy |= key(CK_c);
            input.pick_map |= key(CK_m);
            input.option_2 |= key(CK_x);
            input.reload |= key(CK_r);
            input.grenade_switch |= key(CK_g);
            input.melee |= key(CK_f);
            input.cancel |= key(CK_f);
            input.flashlight |= key(CK_q);
            input.zoom |= key(CK_z) || (input.mouse_buttons & CIMouseButtonEvent::MiddleButton) != 0;
            /* Grabs in forge, throws in physics mode */
            input.grenade |= (input.mouse_buttons & CIMouseButtonEvent::RightButton) != 0;
            input.back |= (!in_menu && key(CK_v)) || (in_menu && key(CK_BackSpace));
        }

        /* Not in freecam or forge, where the d-pad and keys do other things */
        input.scores = physics && ((pad && b.p_up) || (keyboard && key(CK_F1)));
        input.crouch = (pad && b.s_l) || (keyboard && key(CK_LCtrl));
        input.crouch_press |= input.crouch;
        if(!input.crouch_toggle || !physics)
            input.crouch_latched = false;
        else if(input.crouch_press)
            input.crouch_latched = !input.crouch_latched;

        auto& intent = input.intent;
        if(input.jump)
            intent.jump = true;
        if(input.swap)
            intent.swap = true;
        if(input.reload)
            intent.reload = true;
        /* Grenades are for bodies; forge keeps these buttons */
        if(input.grenade && physics)
            intent.grenade = true;
        if(input.grenade_switch && physics)
            intent.grenade_switch = true;
        if(input.melee && physics)
            intent.melee = true;
        if(input.zoom && physics)
            intent.zoom = true;
        if(input.flashlight && physics)
            intent.light++;
        if(in_menu)
        {
            input.movement  = {};
            intent.move     = {};
            intent.throttle = intent.steer = 0.f;
            intent.use = intent.grab = intent.jump = intent.fire = false;
            intent.swap = intent.reload = false;
            intent.grenade = intent.grenade_switch = intent.melee = false;
            intent.zoom = intent.crouch = false;
            intent.forge_turn = {};
            intent.forge_grow = 0.f;
            return;
        }

        /* Forward/right from left stick and WASD */
        Vecf2 move{};
        if(pad)
            move += Vecf2{-axis(state.axes.e.l_y), axis(state.axes.e.l_x)};
        if(keyboard)
            move += Vecf2{
                (key(CK_w) ? 1.f : 0.f) - (key(CK_s) ? 1.f : 0.f),
                (key(CK_d) ? 1.f : 0.f) - (key(CK_a) ? 1.f : 0.f)};
        intent.throttle = std::clamp(move.x, -1.f, 1.f);
        intent.steer    = std::clamp(move.y, -1.f, 1.f);
        /* Clamp, not normalize, so partial stick stays analog */
        if(f32 len2 = glm::dot(move, move); len2 > 1.f)
            move /= std::sqrt(len2);
        intent.move = move;
        intent.use  = (pad && b.x) || (keyboard && key(CK_e));
        intent.crouch = (input.crouch_toggle ? input.crouch_latched : input.crouch) && physics;
        intent.forge_turn = forge_edit ? Vecf2{(b.p_right ? 1.f : 0.f) - (b.p_left ? 1.f : 0.f),
                                               (b.p_up ? 1.f : 0.f) - (b.p_down ? 1.f : 0.f)}
                                       : Vecf2{};
        intent.forge_grow = forge_edit ? -axis(state.axes.e.r_y) : 0.f;
        intent.grab = (pad && state.axes.e.t_r > trigger_pressed) ||
                      (keyboard &&
                       (input.mouse_buttons & CIMouseButtonEvent::RightButton));
        intent.fire = (pad && state.axes.e.t_r > trigger_pressed) ||
                      (keyboard &&
                       (input.mouse_buttons & CIMouseButtonEvent::LeftButton));
        intent.fire2 = (pad && state.axes.e.t_l > trigger_pressed) ||
                       (keyboard &&
                        (input.mouse_buttons & CIMouseButtonEvent::RightButton));
    }

    /* Stops short of straight up or down, where turning would spin the
     * view around; a view already past it may only come back */
    static void clamp_pitch(
        PlayerInput& input, PlayerCamera& cam, PlayerInfo const& info)
    {
        if(input.look_delta.y == 0.f)
            return;
        cam.camera_.refresh_basis(cam.camera, cam.camera_opts);
        f32 const pitch =
            std::asin(std::clamp(cam.camera_.cached.forward.z, -1.f, 1.f));
        auto const& range =
            info.riding.vehicle ? info.riding.pitch_range : info.biped.pitch_range;
        input.look_delta.y = std::clamp(
                                 pitch + input.look_delta.y,
                                 std::min(range.x, pitch),
                                 std::max(range.y, pitch)) -
                             pitch;
    }

    static seat_t seat_of(PlayerInfo const& info)
    {
        if(info.riding.vehicle != 0)
            return seat_t::vehicle;
        return info.mode.physics ? seat_t::body : seat_t::freecam;
    }

    void route(
        Proxy&               p,
        u64                  id,
        PlayerInput&         input,
        PlayerCamera&        cam,
        PlayerInfo&          info,
        NetworkInfo&         net,
        UIEventBus&          ui,
        PhysicsBus&          physics,
        RenderingParameters& render,
        time_point const&    t)
    {
        if(input.rotation)
        {
            cam.camera.rotation  = *std::exchange(input.rotation, std::nullopt);
            net.changes.viewport = true;
        }
        if(input.position)
        {
            cam.camera.position = *std::exchange(input.position, std::nullopt);
            net.changes.transform = net.changes.viewport = true;
        }
        if(input.look_delta != Vecf2{})
        {
            cam.camera_.rotate(
                cam.camera, input.look_delta.x, input.look_delta.y);
            input.look_delta     = {};
            net.changes.viewport = true;
        }
        cam.camera_.refresh_basis(cam.camera, cam.camera_opts);

        /* Remote seats are moved by what the network says of them, or
         * walked here when they have no physics */
        if(info.is_remote())
        {
            if(info.mode.simulated && seat_of(info) == seat_t::body)
                route_body(p, id, input, cam, info, net, physics, false, t);
            return;
        }

        bool const in_menu =
            input.input_mode == PlayerInput::input_mode_t::menu;
        bool const was_in_menu = in_menu;
        bool const was_physics = info.mode.physics;
        /* The main menu tells controllers apart, not seats: a split screen
         * quadrant is its controller's, as for the unowned pads */
        if(in_menu)
        {
            bool const main_menu = p.template subsystem<GameState>().kind == GameState::kind_t::none;
            route_menu(
                input,
                main_menu && cam.controller.index && *cam.controller.index >= 0
                    ? static_cast<u32>(*cam.controller.index)
                    : info.seat_idx,
                ui,
                m_menu_held[id],
                m_frame_dt);
        } else
            m_menu_held.erase(id);
        /* Route even with the menu open (intents cleared) so things stop */
        switch(seat_of(info))
        {
        case seat_t::vehicle:
            route_vehicle(input, cam, info, physics);
            break;
        case seat_t::body:
            route_body(p, id, input, cam, info, net, physics, !in_menu, t);
            break;
        case seat_t::freecam:
            if(auto const around = info.permissions.spectator ? orbit(p, id, input, cam, !in_menu) : std::nullopt)
            {
                cam.camera.position   = *around;
                net.changes.transform = net.changes.viewport = true;
            } else
                route_freecam(input, cam, info, net, !in_menu);
            /* The zoom button has nothing to zoom here: it holds the world still */
            if(!in_menu && input.zoom)
            {
                m_view_paused = !p.template subsystem<TickClock>().paused();
                pause_for_menus(p);
            }
            break;
        }

        /* Start opens and closes the seat's menu from any mode */
        if(input.start)
        {
            bool const to_menu =
                input.input_mode == PlayerInput::input_mode_t::game;
            input.input_mode = to_menu ? PlayerInput::input_mode_t::menu
                                       : PlayerInput::input_mode_t::game;
            render.render_ui = to_menu;
            navigate(
                ui,
                info.seat_idx,
                to_menu ? UINavigation::open : UINavigation::close);
            pause_for_menus(p);
        }

        /* Headless there is no mouse to grab */
        if(auto* mouse = cam.keyboard.enabled ? p.service<comp_app::MouseInput>() : nullptr)
        {
            if(was_in_menu != (input.input_mode == PlayerInput::input_mode_t::menu) ||
                    (was_physics != info.mode.physics))
            {
                if(input.input_mode == PlayerInput::input_mode_t::game && info.mode.physics)
                    mouse->setMouseGrab(true);
                else
                    mouse->setMouseGrab(false);
            }
            /* Loading ui.map opens the menu outside of this */
            if(in_menu && mouse->mouseGrabbed())
                mouse->setMouseGrab(false);
        }

        /* Resampled every frame */
        input.movement = {};
        input.accel    = 1.f;
    }

    /* Back in a body, the world goes on */
    void resume_view(Proxy& p)
    {
        if(!m_view_paused)
            return;
        for(auto ent : p.select<PlayerInfo>())
            if(auto const& info = ent.template get<PlayerInfo>(); !info.is_remote() && seat_of(info) == seat_t::freecam)
                return;
        m_view_paused = false;
        pause_for_menus(p);
    }

    /* A local game stands still while any seat has its menu open or holds
     * it still from freecam, as does
     * a hosted one with nobody joined or a hosted campaign, whose clients
     * follow its clock; a multiplayer game with peers runs on */
    void pause_for_menus(Proxy& p)
    {
        auto const& net = p.subsystem<NetworkState>();
        if(net.client_state != NetworkState::ClientState::None)
            return;
        if(net.server_state != NetworkState::ServerState::None &&
           p.subsystem<GameState>().kind != GameState::kind_t::campaign)
            for(auto ent : p.select<PlayerInfo>())
                if(ent.template get<PlayerInfo>().is_remote())
                    return;
        bool in_menu = p.subsystem<GameState>().film_paused || m_view_paused;
        for(auto ent : p.select<PlayerInput>())
            in_menu |= ent.template get<PlayerInput>().input_mode == PlayerInput::input_mode_t::menu;
        GameEvent            ev{.type = GameEvent::SimulationPause};
        SimulationPauseEvent pause{.paused = in_menu};
        p.subsystem<GameEventBus>().inject(ev, &pause);
    }

    static void navigate(
        UIEventBus& ui, u32 seat_idx, UINavigation::action_t action)
    {
        UIEvent      ev{.type = UIEvent::navigation};
        UINavigation nav{.action = action, .seat_idx = seat_idx};
        ui.inject(ev, &nav);
    }

    /* This seat's menu gets its button presses */
    static void route_menu(
        PlayerInput const& input, u32 seat, UIEventBus& ui, menu_held_t& held, f32 dt)
    {
        std::pair<debounced_button_t const*, UINavigation::action_t> const
            actions[] = {
                {&input.accept, UINavigation::accept},
                {&input.option, UINavigation::option},
                {&input.option_2, UINavigation::option_2},
                {&input.copy, UINavigation::copy},
                {&input.pick_map, UINavigation::pick_map},
                {&input.back, UINavigation::back},
                {&input.left, UINavigation::left},
                {&input.right, UINavigation::right},
                {&input.up, UINavigation::up},
                {&input.down, UINavigation::down},
            };
        for(auto const& [button, action] : actions)
            if(*button)
                navigate(ui, seat, action);
        if(input.left.repeats(held.left, dt))
            navigate(ui, seat, UINavigation::left);
        if(input.right.repeats(held.right, dt))
            navigate(ui, seat, UINavigation::right);
    }

    /* A spectator's camera around a player: swap goes on to the next one,
     * moving lets go. Nothing when it follows nobody */
    std::optional<Vecf3> orbit(Proxy& p, u64 self, PlayerInput const& input, PlayerCamera& cam, bool playing)
    {
        std::map<i32, u64> players;
        for(auto ent : p.template select<PlayerInfo, PlayerCamera>())
        {
            auto [info, theirs] = ent.components();
            auto const* status  = p.template get<BipedStatus>(ent.id());
            if(ent.id() != self && info.spawned && !info.permissions.spectator && !seat_unused(info, theirs) &&
               !(status && status->dead))
                players[static_cast<i32>(info.player_idx)] = ent.id();
        }
        if(playing && input.swap && !players.empty())
        {
            auto const next = players.upper_bound(cam.watched);
            cam.watched     = next != players.end() ? next->first : players.begin()->first;
        } else if((playing && input.movement != Vecf3{}) || !players.contains(cam.watched))
            cam.watched = -1;
        if(cam.watched < 0)
            return std::nullopt;

        u64 const   watched = players[cam.watched];
        Vecf3 const eye     = p.template get<PlayerCamera>(watched)->drawn_eye;
        build_camera_matrix(cam, cam.seen_from()); /* for the look as it turned */
        Vecf3 const back = glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, 1.f};
        Physics::Event   ev{Physics::Event::Raycast};
        Physics::Raycast ray{.from = eye, .to = eye + back * orbit_distance, .ignore = watched};
        p.template subsystem<PhysicsBus>().process(ev, &ray);
        f32 const reach     = ray.hit ? std::max(orbit_distance * ray.fraction - death_wall_gap, 0.f) : orbit_distance;
        return eye + back * reach;
    }

    /* The dead may leave their body to watch: flying, stopped by the level
     * alone, or around a player. Only the view goes, so nothing is touched */
    void spectate(Proxy& p, u64 id, PlayerInput const& input, PlayerCamera& cam)
    {
        bool const playing = input.input_mode == PlayerInput::input_mode_t::game;
        if(!cam.spectating)
        {
            auto const since = m_dead_for.find(id);
            if(!playing || !input.jump || cam.cinematic || since == m_dead_for.end() || since->second < spectate_after ||
               p.template subsystem<GameState>().kind != GameState::kind_t::multiplayer)
                return;
            cam.spectating = cam.view_eye();
            cam.watched    = -1;
            return;
        }
        if(auto const around = orbit(p, id, input, cam, playing))
        {
            cam.spectating = *around;
            return;
        }
        auto moved     = cam.camera;
        moved.position = *cam.spectating;
        if(playing)
            cam.camera_.move(moved, input.movement.x, input.movement.y, input.movement.z, input.accel);
        /* Along what it runs into, a few times over for corners */
        Vecf3 step = moved.position - *cam.spectating;
        for(int slides = 0; slides < 3 && glm::length(step) > 1e-4f; slides++)
        {
            Vecf3 const      dir = glm::normalize(step);
            Physics::Event   ev{Physics::Event::Raycast};
            Physics::Raycast ray{
                .from = *cam.spectating, .to = *cam.spectating + step + dir * death_wall_gap, .structure_only = true};
            p.template subsystem<PhysicsBus>().process(ev, &ray);
            if(!ray.hit)
            {
                *cam.spectating += step;
                break;
            }
            f32 const into = std::abs(glm::dot(dir, ray.normal));
            f32 const gone = std::clamp(
                glm::distance(ray.from, ray.point) - death_wall_gap / std::max(into, .1f), 0.f, glm::length(step));
            *cam.spectating += dir * gone;
            step = dir * (glm::length(step) - gone);
            step -= ray.normal * glm::dot(step, ray.normal);
        }
    }

    /* Flying the camera itself */
    static void route_freecam(
        PlayerInput const& input,
        PlayerCamera&      cam,
        PlayerInfo&        info,
        NetworkInfo&       net,
        bool               playing)
    {
        if(input.movement != Vecf3{})
        {
            cam.camera_.move(
                cam.camera,
                input.movement.x,
                input.movement.y,
                input.movement.z,
                input.accel);
            net.changes.transform = net.changes.viewport = true;
        }
        if(playing && input.back)
            info.mode.physics = true;
    }

    /* A remote seat's newest input, as if sampled here */
    void take_remote_input(u64 id, PlayerInput& input, PlayerCamera& cam)
    {
        auto it = m_remote_inputs.find(id);
        if(it == m_remote_inputs.end())
            return;
        auto const& in      = it->second;
        cam.camera.rotation = in.view;
        cam.camera_.refresh_basis(cam.camera, cam.camera_opts);
        input.intent.move = in.move;
        auto const held   = [&in](InputIntent i) {
            return (in.intents & i) != InputIntent::none;
        };
        input.intent.jump = held(InputIntent::jump);
        input.intent.fire = held(InputIntent::fire);
        auto const pressed =
            std::exchange(m_remote_presses[id], InputIntent::none);
        auto const press = [pressed](bool& intent, InputIntent i) {
            intent = intent || (pressed & i) != InputIntent::none;
        };
        press(input.intent.swap, InputIntent::swap);
        press(input.intent.reload, InputIntent::reload);
        press(input.intent.grenade, InputIntent::grenade);
        press(input.intent.melee, InputIntent::melee);
        press(input.intent.grenade_switch, InputIntent::grenade_switch);
        input.intent.crouch = held(InputIntent::crouch);
    }

    /* A body its peer moves still switches weapons here, and charges a
     * gravity rifle */
    void take_remote_swap(u64 id, PlayerInput& input)
    {
        if(auto it = m_remote_inputs.find(id); it != m_remote_inputs.end())
            input.intent.fire = (it->second.intents & InputIntent::fire) != InputIntent::none;
        auto& pressed = m_remote_presses[id];
        if((pressed & InputIntent::swap) != InputIntent::none)
            input.intent.swap = true;
        pressed = InputIntent::none;
    }

    /* Walking the biped; physics moves the camera after its body */
    void route_body(
        Proxy&              p,
        u64                 id,
        PlayerInput&        input,
        PlayerCamera const& cam,
        PlayerInfo&         info,
        NetworkInfo&        net,
        PhysicsBus&         physics,
        bool                playing,
        time_point const&)
    {
        // TODO: Check for changes in position on physics movement
        net.changes.transform = net.changes.viewport = true;
        if(playing && input.back && info.permissions.freecam)
            info.mode.physics = false;
        if(info.permissions.spectator)
            info.mode.physics = false;

        /* Flatten so looking down doesn't push into the floor */
        auto planar = [](Vecf3 v) {
            v.z      = 0.f;
            f32 len2 = glm::dot(v, v);
            return len2 > 1e-8f ? v / std::sqrt(len2) : Vecf3{};
        };
        /* Each way at its own clip's speed; |move| <= 1 keeps diagonals
         * within the faster of the two */
        /* Walked by the view the tick stepped to, not what is drawn past
         * it, so the heading is the same at any frame rate */
        StandardCamera ticked_basis = cam.camera_;
        if(auto const past = m_past_tick_applied.find(id); past != m_past_tick_applied.end())
        {
            auto ticked = cam.camera;
            ticked_basis.rotate(ticked, -past->second.x, -past->second.y);
            ticked_basis.refresh_basis(ticked, cam.camera_opts);
        }
        auto const&  basis = ticked_basis.cached;
        auto const&  biped = info.biped;
        Vecf2 const& move  = input.intent.move;
        info.crouched      = input.intent.crouch;
        /* No boost on a body: the triggers fire, LCtrl crouches */
        /* Reverse Tag's "it" runs slowly: a timed game with someone it */
        auto const&  game  = p.template subsystem<GameState>();
        bool const   it    = game.timed && game.juggernaut >= 0 && game.juggernaut == static_cast<i32>(info.player_idx);
        f32 const    pace  = (info.crouched ? biped.crouch_speed : 1.f) * (it ? reverse_tag_pace : 1.f) *
                         (game.infected(info.player_idx) ? infected_pace : 1.f) * game.slayer_pace(info.player_idx);
        f32 const    along = move.x >= 0.f ? biped.run_speed : biped.back_speed;
        Vecf3 const  dir   = (planar(basis.forward) * move.x * along +
                           planar(basis.right) * move.y * biped.strafe_speed) *
                          pace * info.speed_scale();

        auto const* data     = p.get<PhysicsData>(id);
        bool const  grounded = data && data->enabled && data->grounded;
        /* Buffer, coyote time and cooldown count ticks, not frames */
        time_point const now{std::chrono::duration_cast<time_point::duration>(std::chrono::microseconds(
            static_cast<libc_types::i64>(p.template subsystem<TickClock>().tick()) * TickClock::tick_us))};
        f32 const   jump     = take_jump(m_jumps[id], input.intent, grounded, now)
                                   ? info.biped.jump_velocity
                                   : 0.f;

        Physics::Event    ev{Physics::Event::Velocity};
        Physics::Velocity velocity{
            .entity_id  = id,
            .velocity   = dir,
            .preserve_z = true,
            .jump       = jump,
        };
        physics.process(ev, &velocity);
    }

    /* Jump with input buffer and coyote time; one jump per press */
    static bool take_jump(
        jump_t&                jump,
        PlayerInput::intent_t& intent,
        bool                   grounded,
        time_point const&      t)
    {
        if(grounded)
            jump.last_grounded = t;
        else
            jump.airborne_seen = true;
        if(!jump.airborne_seen && t - jump.jumped_at > jump_cooldown)
            jump.airborne_seen = true;

        if(!intent.jump)
        {
            jump.pending = false;
            return false;
        }
        if(!jump.pending)
        {
            jump.pending        = true;
            jump.buffered_until = t + jump_buffer;
        }
        if(t > jump.buffered_until)
        {
            intent.jump  = false;
            jump.pending = false;
            return false;
        }
        bool const on_ground =
            grounded || t - jump.last_grounded <= coyote_time;
        if(!jump.airborne_seen || !on_ground)
            return false;
        intent.jump        = false;
        jump.pending       = false;
        jump.airborne_seen = false;
        jump.jumped_at     = t;
        return true;
    }

    /* The eye sinks or rises over the biped's transition, feet kept */
    static void ease_crouch(PlayerCamera& cam, PlayerInfo& info, bool down, duration const& dt)
    {
        f32 const eye  = info.eye_height();
        f32 const step = std::chrono::duration<f32>(dt).count() /
                         std::max(info.biped.crouch_time, 1e-3f);
        info.crouched = down;
        info.crouch   = std::clamp(info.crouch + (down ? step : -step), 0.f, 1.f);
        cam.camera.position.z += info.eye_height() - eye;
    }

    /* Each press steps through the held weapon's zoom levels and back out;
     * another weapon, or the hands doing anything else, drops it */
    void zoom(Proxy& p, u64 id, PlayerInput& input, PlayerCamera& cam, PlayerInfo const& info, f32 dt)
    {
        auto* equip = p.template get<BipedEquipment>(id);
        if(!equip)
            return;
        auto const* held    = equip->held(p.template subsystem<BlamFiles<halo_version>>().load_generation);
        auto const* status  = p.template get<BipedStatus>(id);
        auto const& intent  = input.intent;
        auto&       state   = m_zooms[id];
        i16 const   levels  = held ? held->weapon->zoom_levels : 0;
        bool const  pressed = std::exchange(input.intent.zoom, false);
        u32 const   unzooms = p.template subsystem<CinematicState>().unzooms;
        if(!held || held->tag != state.weapon || seat_of(info) != seat_t::body || std::exchange(state.unzooms, unzooms) != unzooms ||
           (cam.cinematic && !cam.cinematic->theater) || (status && status->dead) || equip->reloading || intent.swap ||
           intent.melee || intent.grenade)
            equip->zoom = 0;
        else if(pressed && levels > 0)
            equip->zoom = static_cast<u8>((equip->zoom + 1) % (levels + 1));
        state.weapon = held ? held->tag : nullptr;
        cam.scoped   = equip->zoom > 0;
        f32 target = 1.f;
        if(equip->zoom > 0)
        {
            Vecf2 const range = held->weapon->zoom_magnification_range;
            target            = std::max(
                levels > 1 ? glm::mix(range.x, range.y, (equip->zoom - 1.f) / (levels - 1.f)) : range.x, 1.f);
        }
        /* Eased in log steps, so each step in and out feels as quick */
        state.shown = std::exp(glm::mix(std::log(state.shown), std::log(target), 1.f - std::exp(-dt * zoom_rate)));
        if(std::abs(state.shown / target - 1.f) < .01f)
            state.shown = target;
        if(state.shown <= 1.f)
        {
            if(state.fov > 0.f)
                cam.camera.fieldOfView = std::exchange(state.fov, 0.f);
            return;
        }
        if(state.fov <= 0.f)
            state.fov = cam.camera.fieldOfView;
        cam.camera.fieldOfView = glm::degrees(
            2.f * std::atan(std::tan(glm::radians(state.fov) * .5f) / state.shown));
        input.look_delta /= state.shown;
        m_past_tick_applied[id] /= state.shown;
    }

    /* A driver steers where they look; the chase camera is Gameplay's */
    static void route_vehicle(
        PlayerInput const&  input,
        PlayerCamera const& cam,
        PlayerInfo const&   info,
        PhysicsBus&         physics)
    {
        if(!info.riding.driver || info.riding.exiting)
            return;
        Physics::Event ev{Physics::Event::Drive};
        Physics::Drive drive{
            .vehicle  = info.riding.vehicle,
            .throttle = input.intent.throttle,
            .steer    = input.intent.steer,
            .aim      = cam.camera_.cached.forward,
        };
        physics.process(ev, &drive);
    }

    static void update_camera(PlayerCamera& cam)
    {
        /* CameraControl draws cutscenes; a film's free camera only the view */
        if(cam.cinematic && cam.cinematic->theater)
        {
            auto const keep = cam.matrix;
            build_camera_matrix(cam, cam.camera.position + cam.view_offset);
            cam.matrix = keep;
            return;
        }
        if(cam.cinematic)
            return;
        build_camera_matrix(cam, cam.seen_from() + cam.view_offset);
    }

    /* Behind and above the body along where the player looks, short of any
     * wall in the way */
    Vecf3 death_view(Proxy& p, u64 id, PlayerCamera const& cam, duration const& dt)
    {
        f32& since = m_dead_for[id];
        since += std::chrono::duration<f32>(dt).count();
        f32 const pull  = glm::smoothstep(0.f, 1.f, std::min(since / death_pull_time, 1.f));
        Vecf3 const ahead = glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, -1.f};
        Vecf3 const back  = glm::normalize(-ahead + Vecf3{0.f, 0.f, death_rise});
        f32 reach = death_distance * pull;
        Physics::Event   ev{Physics::Event::Raycast};
        Physics::Raycast ray{
            .from   = cam.camera.position,
            .to     = cam.camera.position + back * reach,
            .ignore = id,
        };
        p.template subsystem<PhysicsBus>().process(ev, &ray);
        if(ray.hit)
            reach = std::max(reach * ray.fraction - death_wall_gap, 0.f);
        return back * reach;
    }

    /* Biped under its camera, yaw only; riders are placed by Gameplay */
    static void place_biped(
        PlayerCamera const& cam, PlayerInfo const& info, Model& model)
    {
        Vecf3 const forward =
            glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, -1.f};
        model.position =
            cam.camera.position - Vecf3{0, 0, info.eye_height()};
        model.rotation  = Quatf(Vecf3(0, 0, std::atan2(forward.y, forward.x)));
        model.transform = glm::translate(Matf4(1), model.position) *
                          glm::mat4_cast(model.rotation);
    }

    /* Unowned controllers drive menus by index, for split-screen joins */
    void menu_pads(
        Proxy&                                 p,
        comp_app::interfaces::ControllerInput* controllers,
        UIEventBus&                            ui,
        RenderingParameters const&             render)
    {
        if(!controllers || !render.render_ui)
            return;

        std::array<bool, 4> owned{};
        for(auto player : p.select<PlayerCamera>())
            if(auto const& index = player.get<PlayerCamera>().controller.index;
               index && *index >= 0 &&
               static_cast<size_t>(*index) < owned.size())
                owned[*index] = true;

        u32 const count = std::min<u32>(controllers->count(), m_pads.size());
        for(u32 idx = 0; idx < count; ++idx)
        {
            auto& pad = m_pads[idx];
            if(owned[idx])
            {
                pad = {};
                continue;
            }
            auto const buttons = controllers->state(idx).buttons.e;
            pad.accept |= buttons.a;
            pad.back |= buttons.b || buttons.back;
            pad.option |= buttons.y;
            pad.option_2 |= buttons.x;
            pad.copy |= buttons.b_l;
            pad.pick_map |= buttons.b_r;
            pad.up |= buttons.p_up;
            pad.down |= buttons.p_down;
            pad.left |= buttons.p_left;
            pad.right |= buttons.p_right;

            drive_menu(ui, idx, pad);
        }
        using namespace Coffee::Input;
        if(!m_keys_apart)
        {
            m_keys = {};
            return;
        }
        for(auto player : p.select<PlayerCamera, PlayerInput>())
        {
            auto [cam, input] = player.components();
            if(!cam.keyboard.enabled || input.input_mode != PlayerInput::input_mode_t::menu)
                continue;
            auto const key = [&held = input.keys](u16 k) { return StandardCamera::has_key(held, k); };
            m_keys.accept |= key(CK_EnterCR) || key(CK_EnterNL) || key(CK_KP_Enter);
            m_keys.back |= key(CK_BackSpace);
            m_keys.option |= key(CK_HTab);
            m_keys.option_2 |= key(CK_x);
            m_keys.copy |= key(CK_c);
            m_keys.pick_map |= key(CK_m);
            m_keys.up |= key(CK_Up);
            m_keys.down |= key(CK_Down);
            m_keys.left |= key(CK_Left);
            m_keys.right |= key(CK_Right);
            drive_menu(ui, *p.template subsystem<LocalLobby>().keyboard_slot, m_keys);
            break;
        }
    }

    /* A menu's presses, from what no seat reads */
    void drive_menu(UIEventBus& ui, u32 idx, menu_pad_t& pad)
    {
        std::pair<debounced_button_t*, UINavigation::action_t> const
            actions[] = {
                {&pad.accept, UINavigation::accept},
                {&pad.back, UINavigation::back},
                {&pad.option, UINavigation::option},
                {&pad.option_2, UINavigation::option_2},
                {&pad.copy, UINavigation::copy},
                {&pad.pick_map, UINavigation::pick_map},
                {&pad.up, UINavigation::up},
                {&pad.down, UINavigation::down},
                {&pad.left, UINavigation::left},
                {&pad.right, UINavigation::right},
            };
        if(pad.left.repeats(pad.held.left, m_frame_dt))
            navigate(ui, idx, UINavigation::left);
        if(pad.right.repeats(pad.held.right, m_frame_dt))
            navigate(ui, idx, UINavigation::right);
        for(auto const& [button, action] : actions)
        {
            if(*button)
                navigate(ui, idx, action);
            button->frame_end();
        }
    }

    time_point                m_last_time{};
    std::optional<libc_types::u64> m_last_tick{};
    /*! The plug's input recorder, told what each tick played */
    std::function<void(
        libc_types::u64, libc_types::u32, libc_types::u16, std::array<libc_types::i16, 6> const&)> const*
        record_input{nullptr};
    bool const* plug_enabled{nullptr}; /*!< A dummy plug is driving */
    std::map<u64, Vecf2> m_past_tick;         /*!< Stick look drawn past the last tick */
    std::map<u64, Vecf2> m_past_tick_applied; /*!< The same, as zoom left it */
    std::map<u64, Vecf3> m_freecam_past;      /*!< Freecam drawn past the last tick */
    static constexpr f32 freecam_steps_per_tick = 2.f;
    /*! Freecam speeds are tuned as steps at this frame time */
    static constexpr std::chrono::microseconds freecam_reference{16667};
    std::unique_ptr<TickQueue> m_ticks;
    std::shared_ptr<GameEventBus::queue_type<PlayerTickInputEvent>>
                                        m_remote_queue;
    std::map<u64, PlayerTickInputEvent> m_remote_inputs; /*!< Newest per body */
    std::map<u64, InputIntent> m_remote_presses; /*!< Not yet acted on */
    bool                       m_postgame_sent{false};
    static constexpr libc_types::f32 reverse_tag_pace = .6f; /* of a run, my pick */
    static constexpr libc_types::f32 infected_pace    = 1.2f; /* Infection's infected outrun the humans */
    std::map<u64, InputIntent> m_presses;        /*!< Local, not yet sent */
    std::map<u64, f32>         m_dead_for; /*!< Seconds dead, for the camera */
    std::map<u64, Vecf2>       m_look; /*!< Device look since the last tick */
    std::map<u64, jump_t>     m_jumps;
    std::map<u64, zoom_t>     m_zooms;
    static constexpr f32      zoom_rate = 25.f; /*!< Per second; most of the way in ~0.12 s */
    std::array<menu_pad_t, 4> m_pads{};
    menu_pad_t                m_keys{};            /*!< The keyboard, in a quadrant of its own */
    bool                      m_keys_apart{false};
    std::map<u64, menu_held_t> m_menu_held;
    f32                        m_frame_dt{0.f};
    bool                       m_view_paused{false}; /*!< Held still from freecam or Forge */
    bool                       m_menu_left{false}; /*!< A menu closed without start; the pause is decided again */
};

void alloc_player_controller(compo::EntityContainer& e)
{
    using namespace Coffee::Input;

    auto& controller   = e.register_subsystem_inplace<PlayerController>();
    controller.m_ticks = std::make_unique<TickQueue>(e.subsystem_cast<GameEventBus>());
#if defined(FEATURE_ENABLE_ComponentBundleSetup_DummyPlug)
    /* The input recorder hears what each tick played */
    auto& plug_config       = e.subsystem_cast<comp_app::AppLoader>()
                            .config<comp_app::dummy_plug::Config>();
    controller.record_input = &plug_config.tick_input;
    controller.plug_enabled = &plug_config.enabled;
#endif
    controller.m_remote_queue =
        e.subsystem_cast<GameEventBus>()
            .addQueuedEventFunction<PlayerTickInputEvent>(
                0, [&controller](GameEvent&, PlayerTickInputEvent* input) {
                    if(input->origin != MapLoadEvent::Remote)
                        return;
                    /* Presses between the ticks taken here count too */
                    auto& last = controller.m_remote_inputs[input->player];
                    controller.m_remote_presses[input->player] |=
                        input->intents & ~last.intents;
                    last = *input;
                });

    enum class input_mode_t
    {
        physics_only,
        flycam_only,
        gameplay_mode,
        menu_mode,
        all,
    };

    /* The keyboard seat: whichever camera takes the keyboard */
    auto keyboard_input = [&e](input_mode_t mode) -> PlayerInput* {
        for(auto entity :
            e.select<PlayerCamera, PlayerInput, PlayerInfo, NetworkInfo>())
        {
            auto [cam, input, info, net] = entity.components();
            if(cam.keyboard.enabled && info.permissions.camera)
            {
                const bool in_game = input.input_mode == PlayerInput::input_mode_t::game;
                if(mode == input_mode_t::all)
                    ;
                else if(mode == input_mode_t::menu_mode && !in_game)
                    ;
                else if(mode == input_mode_t::gameplay_mode && in_game)
                    ;
                else if(mode == input_mode_t::physics_only && in_game && info.mode.physics)
                    ;
                else if(mode == input_mode_t::flycam_only && in_game && !info.mode.physics)
                    ;
                else
                    continue;
                net.changes.viewport = net.changes.transform = true;
                return &input;
            }
        }
        return nullptr;
    };

    auto* input_bus = e.service<comp_app::BasicEventBus<CIEvent>>();
    input_bus->addEventHandler(
        1024, StandardCamera::KeyboardInput([keyboard_input] {
            auto* input = keyboard_input(input_mode_t::all);
            return input ? &input->keys : nullptr;
        }));
    /* Fingers steer by the touch overlay, not as a mouse */
    input_bus->addEventFunction<CIMouseMoveEvent>(1024, [keyboard_input](CIEvent&, CIMouseMoveEvent* move) {
        if(move->touch)
            return;
        if(auto* input = keyboard_input(input_mode_t::physics_only))
            input->look_delta -= move->delta * input->mouse_speed;
    });
    input_bus->addEventHandler(
        1024, StandardCamera::MouseInput([keyboard_input] {
            auto* input = keyboard_input(input_mode_t::flycam_only);
            return input ? &input->look_delta : nullptr;
        }, CIMouseButtonEvent::LeftButton));
    /* Latched from the event, so a tap shorter than a frame still jumps */
    input_bus->addEventFunction<CIKeyEvent>(
        1024, [keyboard_input](CIEvent&, CIKeyEvent* key) {
            if(key->key != CK_Space ||
               !(key->mod & CIKeyEvent::PressedModifier) ||
               (key->mod & CIKeyEvent::RepeatedModifier))
                return;
            if(auto* input = keyboard_input(input_mode_t::gameplay_mode))
                input->jump |= true;
        });
    input_bus->addEventFunction<CIMouseButtonEvent>(
        1024, [&e](CIEvent&, CIMouseButtonEvent* button) {
            if(button->mod & CIMouseButtonEvent::Touch)
                return;
            for(auto entity : e.select<PlayerCamera, PlayerInput>())
            {
                auto [cam, input] = entity.components();
                if(!cam.keyboard.enabled)
                    continue;
                if(button->mod == CIMouseButtonEvent::Pressed)
                    input.mouse_buttons |= button->btn;
                else
                    input.mouse_buttons &= ~u32(button->btn);
            }
        });

    if constexpr(compile_info::platform::is_android)
    {
        /* Android's back action opens and closes the menu like start */
        auto& app_bus =
            e.subsystem_cast<comp_app::BasicEventBus<comp_app::AppEvent>>();
        app_bus.addEventFunction<comp_app::NavigationEvent>(
            0, [&e](comp_app::AppEvent&, comp_app::NavigationEvent* nav) {
                if(nav->navigation_type != comp_app::NavigationEvent::Back)
                    return;
                for(auto player : e.select<PlayerCamera, PlayerInput>())
                {
                    auto [cam, input] = player.components();
                    if(cam.keyboard.enabled)
                        input.start = true;
                }
            });
    }

    /* B or a resume button closed the menu without start */
    e.subsystem_cast<UIEventBus>().addEventFunction<UIMenuLeave>(
        0, [&e, &controller](UIEvent&, UIMenuLeave* leave) {
            controller.m_menu_left = true;
            for(auto player : e.select<PlayerInfo, PlayerInput>())
            {
                auto [info, input] = player.components();
                if(info.seat_idx == leave->seat_idx)
                    input.input_mode = PlayerInput::input_mode_t::game;
            }
            e.subsystem_cast<RenderingParameters>().render_ui = false;
        });
}
