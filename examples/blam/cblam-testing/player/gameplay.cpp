#include "player/gameplay.h"

#include "loading/blam_files.h"
#include "components.h"
#include "game/ctf.h"
#include "data.h"
#include "animation/model_markers.h"
#include "physics.h"
#include "selected_version.h"
#include "combat/weapons.h"
#include "network/networking.h"
#include "ticks.h"
#include "world/seats.h"

#include <coffee/components/proxy.h>
#include <coffee/components/restricted_subsystem.h>
#include <coffee/core/debug/formatting.h>

#include <map>
#include <set>
#include <vector>

using GameplayManifest = compo::SubsystemManifest<
    type_list_t<
        PlayerInfo,
        const PlayerInput,
        PlayerCamera,
        NetworkInfo,
        Model,
        const ObjectPhysics,
        PhysicsData,
        const AnimationPlayback,
        const BipedEquipment,
        const BipedStatus>,
    type_list_t<
        GameEventBus,
        PhysicsBus,
        const BlamFiles<halo_version>,
        const LoadingStatus,
        const NetworkState,
        const TickClock>,
    empty_list_t>;

struct Gameplay : compo::RestrictedSubsystem<Gameplay, GameplayManifest>
{
    using type  = Gameplay;
    using Proxy = compo::proxy_of<GameplayManifest>;

    Gameplay()
    {
        /* After physics has moved vehicles, before the graphics loop
         * builds cameras from them */
        this->priority = 898;
    }

    void start_restricted(Proxy& p, time_point const&)
    {
        auto const tick   = p.template subsystem<TickClock>().tick();
        bool const ticked = std::exchange(m_tick, tick) != tick;
        auto& physics = p.template subsystem<PhysicsBus>();
        auto& game    = p.template subsystem<GameEventBus>();
        if(auto const generation =
               p.template subsystem<BlamFiles<halo_version>>().load_generation;
           generation != m_seats_generation)
        {
            m_seats.clear();
            m_leaving.clear();
            m_seats_generation = generation;
            m_flag_looked        = false;
        }

        for(auto player : p.template select<
                          PlayerInfo,
                          PlayerInput,
                          PlayerCamera,
                          NetworkInfo>())
        {
            auto [info, input, cam, net] = player.components();
            if(info.is_remote())
            {
                /* The server hands out swaps by what a client's body looks at */
                if(!p.template subsystem<NetworkState>().replica)
                    offer(p, player.id(), info, cam, true);
                continue;
            }
            bool const playing =
                input.input_mode == PlayerInput::input_mode_t::game;

            /* Forge: carry what the cursor (screen centre) points at */
            Physics::Event grab_ev{Physics::Event::Grab};
            Physics::Grab  grab{
                 .entity_id = player.id(),
                 .origin    = cam.camera.position,
                 .to_world  = Quatf(glm::transpose(Matf3(cam.rotation))),
                 .held      = playing && input.intent.grab &&
                         info.permissions.camera && !info.mode.physics &&
                         info.riding.vehicle == 0,
                 .turn      = input.intent.forge_turn,
                 .grow      = input.intent.forge_grow,
            };
            physics.process(grab_ev, &grab);

            /* The dead give up their seat, so they come back on foot */
            if(auto const* status = p.template get<BipedStatus>(player.id());
               status && status->dead && info.riding.vehicle != 0)
            {
                m_leaving.erase(player.id());
                leave_vehicle(p, player.id());
            }

            offer(p, player.id(), info, cam, playing);
            bool& was_using = m_using[player.id()];
            if(playing && input.intent.use && !was_using)
                use(p, game, player.id(), info);
            was_using = input.intent.use;
            settle_asked(p, info);

            if(info.riding.vehicle != 0)
                ride(p, player.id(), info, cam, net);
        }

        /* Seat changes keep to ticks, so they land alike at any frame rate */
        for(auto const& enter : ticked ? std::exchange(m_enters, {}) : decltype(m_enters){})
            enter_vehicle(p, enter);
        for(auto const& exit : ticked ? std::exchange(m_exits, {}) : decltype(m_exits){})
            exit_vehicle(p, exit);
        for(auto it = m_leaving.begin(); ticked && it != m_leaving.end();)
        {
            if(it->second > m_tick)
            {
                ++it;
                continue;
            }
            leave_vehicle(p, it->first);
            it = m_leaving.erase(it);
        }

        for(auto rider : p.template select<PlayerInfo, Model>())
        {
            auto [info, model] = rider.components();
            if(info.riding.vehicle != 0)
                seat(p, info, model);
        }
    }

    /* A rider sits at its seat's marker, moving with the vehicle and with
     * the node the marker hangs off as it is posed (a cryotube tilts) */
    void seat(Proxy& p, PlayerInfo const& info, Model& model)
    {
        auto const* vehicle = p.template get<Model>(info.riding.vehicle);
        auto const* taken   = vehicle ? seat_of(p, *vehicle, info.riding.seat) : nullptr;
        if(!taken || !taken->marker)
            return;
        Matf4       seat = taken->marker->transform;
        auto const* anim = p.template get<AnimationPlayback>(info.riding.vehicle);
        auto const  node = static_cast<size_t>(taken->marker->node);
        if(anim && taken->marker->node >= 0 && node < anim->pose.size())
            seat = anim->pose[node] * seat;
        /* On the vehicle's tick pose, drawn on its drawn one */
        Matf4 const world = vehicle->placed() * seat;
        model.position    = Vecf3(world[3]);
        model.rotation    = glm::normalize(Quatf(Matf3(world)));
        model.transform   = vehicle->transform * seat;
    }

    /* A rider gets out; anyone else boards the seat on offer, or asks for it */
    void use(Proxy& p, GameEventBus& game, u64 player, PlayerInfo& info)
    {
        if(info.riding.vehicle != 0)
        {
            GameEvent            ev{.type = GameEvent::UnitExitVehicle};
            UnitExitVehicleEvent exit{.unit = player};
            game.process(ev, &exit);
            return;
        }
        if(info.offered.vehicle == 0 || info.offered.seat < 0)
            return;
        if(info.offered.occupant == 0)
        {
            board(p, game, player, info.offered.vehicle, info.offered.seat);
            return;
        }
        info.asked = {
            .vehicle = info.offered.vehicle,
            .seat    = info.offered.seat,
            .until   = m_tick + ask_ticks,
        };
        /* A client's server hears of it with its seat, and decides */
        if(p.template subsystem<NetworkState>().replica)
            return;
        GameEvent            ev{.type = GameEvent::UnitExitVehicle};
        UnitExitVehicleEvent exit{.unit = info.offered.occupant};
        game.process(ev, &exit);
    }

    void board(Proxy& p, GameEventBus& game, u64 player, u64 vehicle_id, i16 seat)
    {
        auto const* vehicle = p.template get<Model>(vehicle_id);
        auto const* taken   = vehicle ? seat_of(p, *vehicle, seat) : nullptr;
        if(!taken)
            return;
        GameEvent             ev{.type = GameEvent::UnitEnterVehicle};
        UnitEnterVehicleEvent enter{
            .unit       = player,
            .vehicle    = vehicle_id,
            .seat_index = seat};
        game.process(ev, &enter);
    }

    /* Asked until the seat is free, which another press then boards */
    void settle_asked(Proxy& p, PlayerInfo& info)
    {
        auto const& asked = info.asked;
        if(asked.vehicle != 0 && (info.riding.vehicle != 0 || m_tick >= asked.until ||
                                  !taken_seats(p, asked.vehicle).contains(asked.seat)))
            info.asked = {};
    }

    /* How squarely the view looks at a point: the cosine to it */
    static f32 facing(PlayerCamera const& cam, Vecf3 const& at)
    {
        Vecf3 const view = glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, -1.f};
        Vecf3 const to   = at - cam.camera.position;
        return glm::dot(to, to) > 1e-6f ? glm::dot(view, glm::normalize(to)) : 1.f;
    }

    /* What a press of use would do: the seat in reach, or the weapon it
     * would swap for, whichever is nearer the centre of the view */
    void offer(Proxy& p, u64 player, PlayerInfo& info, PlayerCamera const& cam, bool playing)
    {
        info.offered = {};
        if(!playing || info.riding.vehicle != 0 || !info.mode.physics)
            return;
        auto const seat   = nearest_seat(p, info, cam);
        auto const weapon = nearest_weapon(p, player, info, cam);
        f32 const  seat_facing =
            seat ? facing(cam, entry_point(p, *p.template get<Model>(seat->vehicle), seat->seat, cam.camera.position)
                                   .value_or(cam.camera.position))
                 : -2.f;
        if(weapon && weapon->second > seat_facing)
            info.offered.weapon = weapon->first;
        else if(seat)
        {
            info.offered.vehicle  = seat->vehicle;
            info.offered.seat     = seat->seat;
            info.offered.occupant = seat->occupant;
        }
    }

    /* The weapon within arm's reach it would swap the one in hand for,
     * the one looked at most squarely, with how squarely */
    std::optional<std::pair<u64, f32>> nearest_weapon(
        Proxy& p, u64 player, PlayerInfo const& info, PlayerCamera const& cam)
    {
        auto const* equip = p.template get<BipedEquipment>(player);
        if(!equip)
            return std::nullopt;
        auto const& magic = p.template subsystem<BlamFiles<halo_version>>().container.magic;
        if(!std::exchange(m_flag_looked, true))
            m_flag = flag_weapon(p.template subsystem<BlamFiles<halo_version>>());
        std::optional<std::pair<u64, f32>> best;
        for(auto item : p.template select<Model, NetworkInfo>())
        {
            auto [model, net] = item.components();
            auto const* tag   = model.origin_object;
            if(!tag || !tag->matches(blam::tag_class_t::weap) || tag == m_flag || net.instance_id == 0 ||
               SpawnObjectEvent::is_impostor(net.instance_id) ||
               p.template get<PlayerInfo>(item.id()) || !within_pickup_reach(info, cam, model.position))
                continue;
            /* The kind in hand only for a fresher battery, the slung one not
             * at all; another kind only once both hands are full */
            auto const& [held, slung] = equip->weapons;
            if(slung.tag == tag || (held.tag == tag ? !fresher_battery(held, model.item_age, magic) : !slung.weapon))
                continue;
            f32 const square = facing(cam, model.position);
            if(!best || square > best->second)
                best = std::pair{item.id(), square};
        }
        return best;
    }

    struct seat_offer_t
    {
        u64 vehicle;
        i16 seat;
        u64 occupant{0}; /*!< Who would have to get out of it */
    };

    /* The free seat whose entry point is nearest the feet, within arm's
     * reach of it; with none, the one looked at whose rider would yield it */
    std::optional<seat_offer_t> nearest_seat(
        Proxy& p, PlayerInfo const& info, PlayerCamera const& cam)
    {
        Vecf3 const feet =
            cam.camera.position - Vecf3{0, 0, info.eye_height()};
        using world::seat_flags_t;
        f32 closest = std::numeric_limits<f32>::max(), closest_yielded = closest;
        std::optional<seat_offer_t> chosen, yielded;
        for(auto object : p.template select<Model, ObjectPhysics>())
        {
            auto [vehicle, physics] = object.components();
            if(!physics.drive || !physics.player_enterable || vehicle.body <= 0.f ||
               glm::distance(vehicle.position, feet) > vehicle_reach)
                continue;
            auto const taken = taken_seats(p, object.id());
            auto const& seats = seats_of(p, vehicle);
            bool driven = false;
            for(i16 i = 0; i < static_cast<i16>(seats.size()); i++)
                if(taken.contains(i) && seats[i].is(seat_flags_t::driver))
                    driven = true;
            for(i16 i = 0; i < static_cast<i16>(seats.size()); i++)
            {
                if(!seats[i].is(seat_flags_t::offered))
                    continue;
                u64 const occupant = taken.contains(i) ? seated_npc(p, object.id(), i) : 0;
                if(taken.contains(i) && !yields(p, occupant, cam))
                    continue;
                /* A tank's side seats wait for its driver */
                if(!driven && seats[i].is(seat_flags_t::needs_driver))
                    continue;
                auto const at = entry_point(p, vehicle, i, feet);
                if(!at || std::abs(at->z - feet.z) > seat_rise)
                    continue;
                if(f32 d = glm::distance(Vecf2(*at), Vecf2(feet)); d < seats[i].reach && d < (occupant ? closest_yielded : closest))
                {
                    (occupant ? closest_yielded : closest) = d;
                    (occupant ? yielded : chosen)          = seat_offer_t{object.id(), i, occupant};
                }
            }
        }
        return chosen ? chosen : yielded;
    }

    /* A rider who gets out when asked, and is looked at */
    bool yields(Proxy& p, u64 rider, PlayerCamera const& cam)
    {
        auto const* body  = rider ? p.template get<ObjectPhysics>(rider) : nullptr;
        auto const* model = rider ? p.template get<Model>(rider) : nullptr;
        return body && body->yields && model && facing(cam, model->position) > ask_facing;
    }

    /* The vehicle's seats: its loader's, or read from its Halo 1 unit tag */
    world::vehicle_seats_t const& seats_of(Proxy& p, Model const& vehicle)
    {
        if(vehicle.seats)
            return *vehicle.seats;
        auto [it, fresh] = m_seats.try_emplace(std::pair{vehicle.origin_object, vehicle.tag});
        if(fresh && vehicle.origin_object)
            it->second = read_seats(p, vehicle);
        return it->second;
    }

    world::vehicle_seat_t const* seat_of(Proxy& p, Model const& vehicle, i16 seat)
    {
        auto const& seats = seats_of(p, vehicle);
        return seat >= 0 && static_cast<size_t>(seat) < seats.size() ? &seats[static_cast<size_t>(seat)] : nullptr;
    }

    static world::vehicle_seats_t read_seats(Proxy& p, Model const& vehicle)
    {
        auto const& files = p.template subsystem<BlamFiles<halo_version>>();
        auto const& magic = files.container.magic;
        auto const  unit  = vehicle.origin_object->data<blam::scn::unit>(magic);
        if(!unit.has_value())
            return {};
        auto const seats = unit.value()[0].seats.data(magic);
        if(!seats.has_value())
            return {};
        auto const marker = [&](std::string const& name) {
            return vehicle.tag ? bind_marker_node(*vehicle.tag, name, magic) : std::nullopt;
        };
        blam::tag_index_view<halo_version> index(files.container);
        world::vehicle_seats_t             out;
        for(auto const& seat : seats.value())
        {
            using tag_flags_t = blam::scn::unit::seat_t::seat_flags_t;
            using world::seat_flags_t;
            std::string const name(seat.marker_name.str());
            auto&             to = out.emplace_back(world::vehicle_seat_t{
                            .label  = std::string(seat.label.str()),
                            .marker = marker(name),
                            .camera = marker(std::string(seat.camera_marker_name.str())),
            });
            for(auto const& [has, means] : {
                    std::pair{tag_flags_t::driver, seat_flags_t::driver},
                    std::pair{tag_flags_t::gunner, seat_flags_t::gunner},
                    std::pair{tag_flags_t::third_person_camera, seat_flags_t::chase},
                    std::pair{tag_flags_t::allows_weapons, seat_flags_t::armed},
                    std::pair{tag_flags_t::not_valid_without_driver, seat_flags_t::needs_driver}})
                if((seat.flags & has) != tag_flags_t::none)
                    to.flags |= means;
            /* Seats without a HUD name (text 0, a placeholder) are for
             * AI and cutscenes: dropship slots, the cryotube */
            if(seat.hud_text_message_index != 0)
                to.flags |= seat_flags_t::offered;
            if(auto const entry = marker(name + " enter"))
                to.entries.push_back(*entry);
            if(seat.pitch_range.x < seat.pitch_range.y)
                to.pitch_range = seat.pitch_range;
            if(auto tracks = seat.camera_tracks.data(magic); tracks.has_value() && !tracks.value().empty())
                if(auto track = index.template data<blam::scn::camera_track>(tracks.value()[0].track); track.has_value())
                    if(auto points = track.value()->control_points.data(magic); points.has_value())
                        for(auto const& point : points.value())
                            to.track.push_back(point.position);
        }
        return out;
    }

    /* Seats players sit in, and those the scripts and AI seated */
    std::set<i16> taken_seats(Proxy& p, u64 vehicle)
    {
        std::set<i16> taken;
        for(auto rider : p.template select<PlayerInfo>())
            if(auto const& riding = rider.template get<PlayerInfo>().riding;
               riding.vehicle == vehicle)
                taken.insert(riding.seat);
        for(auto rider : p.template select<ObjectPhysics>())
            if(auto const& body = rider.template get<ObjectPhysics>();
               body.seated && body.seated_in == vehicle && !p.template get<PlayerInfo>(rider.id()))
                taken.insert(body.seat);
        return taken;
    }

    /* Where a seat is got into and out of, the place nearest `from` */
    std::optional<Vecf3> entry_point(Proxy& p, Model const& vehicle, i16 index, Vecf3 const& from)
    {
        auto const* seat = seat_of(p, vehicle, index);
        if(!seat)
            return std::nullopt;
        std::optional<Vecf3> nearest;
        auto const           consider = [&](bound_marker_t const& marker) {
            Vecf3 const at = Vecf3(vehicle.placed() * marker.transform[3]);
            if(!nearest || glm::distance(at, from) < glm::distance(*nearest, from))
                nearest = at;
        };
        for(auto const& entry : seat->entries)
            consider(entry);
        if(!nearest && seat->marker)
            consider(*seat->marker);
        return nearest;
    }

    /* Seats flagged for it get the chase camera behind the vehicle along
     * the view; the rest see from the rider's eyes */
    void ride(Proxy& p, u64 rider, PlayerInfo& info, PlayerCamera& cam, NetworkInfo& net)
    {
        using world::seat_flags_t;
        auto const* vehicle = p.template get<Model>(info.riding.vehicle);
        if(!vehicle)
        {
            info.riding = {};
            return;
        }
        auto const* seat         = seat_of(p, *vehicle, info.riding.seat);
        info.riding.chase        = !seat || !seat->marker || seat->is(seat_flags_t::chase);
        info.riding.armed        = seat && seat->is(seat_flags_t::armed);
        info.riding.pitch_range  = seat ? seat->pitch_range : Vecf2{-1.5f, 1.5f};
        /* The seat's own camera marker, else the rider's head */
        auto const* eye = seat && seat->camera ? &*seat->camera : nullptr;
        if(!info.riding.chase && eye)
            cam.camera.position = Vecf3(vehicle->transform * eye->transform[3]);
        else if(!info.riding.chase)
            cam.camera.position = rider_eye(p, rider, info).value_or(
                Vecf3(vehicle->transform * seat->marker->transform[3]) +
                Vecf3{0.f, 0.f, info.biped.eye_height});
        else
        {
            Vecf3 const view =
                glm::transpose(Matf3(cam.rotation)) * Vecf3{0.f, 0.f, -1.f};
            Vecf2 const flat  = Vecf2(view);
            f32 const   yaw   = glm::dot(flat, flat) > 1e-6f ? std::atan2(flat.y, flat.x) : 0.f;
            f32 const   pitch = std::asin(std::clamp(view.z, -1.f, 1.f));
            /* The track's points stand off the seat's camera marker, which
             * on a turret rides the gun, so the view clears it */
            Vecf3 const base = eye ? Vecf3(vehicle->transform * eye->transform[3]) : vehicle->position;
            if(auto behind = seat ? track_point(*seat, pitch) : std::nullopt)
                cam.camera.position = base + glm::angleAxis(yaw, Vecf3{0.f, 0.f, 1.f}) * *behind;
            else
                cam.camera.position =
                    vehicle->position + Vecf3{0.f, 0.f, chase_height} -
                    view * chase_distance;
        }
        net.changes.transform = net.changes.viewport = true;
    }

    /* Where the seat's camera track puts the eye for a pitch, about the
     * vehicle in the look's frame: its points run from looking straight
     * down to straight up */
    static std::optional<Vecf3> track_point(world::vehicle_seat_t const& seat, f32 pitch)
    {
        auto const& points = seat.track;
        if(points.size() < 2)
            return std::nullopt;
        f32 const at = (pitch / glm::pi<f32>() + .5f) * static_cast<f32>(points.size() - 1);
        auto const i = static_cast<size_t>(std::clamp(at, 0.f, static_cast<f32>(points.size() - 2)));
        return glm::mix(points[i], points[i + 1], std::clamp(at - static_cast<f32>(i), 0.f, 1.f));
    }

    /* A rider sees out along its seat to begin with; a remote one's view
     * is its own to send */
    void face_seat(Proxy& p, u64 rider, Model const& vehicle, i16 seat)
    {
        auto*       cam   = p.template get<PlayerCamera>(rider);
        auto const* taken = seat_of(p, vehicle, seat);
        if(!cam || !taken || !taken->marker)
            return;
        Vecf3 const forward = Matf3(vehicle.placed() * taken->marker->transform) * Vecf3{1.f, 0.f, 0.f};
        f32 const   yaw     = std::atan2(forward.y, forward.x);
        cam->camera.rotation = glm::angleAxis(glm::pi<f32>() - yaw, Vecf3{0.f, 1.f, 0.f});
        if(auto* net = p.template get<NetworkInfo>(rider))
            net->changes.viewport = true;
    }

    /* The rider's camera marker, where its seated pose holds it */
    std::optional<Vecf3> rider_eye(Proxy& p, u64 rider, PlayerInfo const& info)
    {
        auto const* body = p.template get<Model>(rider);
        auto const* anim = p.template get<AnimationPlayback>(rider);
        i32 const   node = info.biped.camera_node;
        if(!body || !anim || node < 0 || static_cast<size_t>(node) >= anim->pose.size())
            return std::nullopt;
        return Vecf3((body->transform * anim->pose[node] * info.biped.camera_marker)[3]);
    }

    /* Seats come from the vehicle's unit tag; a seat is taken while another
     * player rides in it */
    void enter_vehicle(Proxy& p, UnitEnterVehicleEvent const& enter)
    {
        auto* info    = p.template get<PlayerInfo>(enter.unit);
        auto* vehicle = p.template get<Model>(enter.vehicle);
        if(!info || !vehicle || info->riding.vehicle != 0)
            return;
        auto const& seats = seats_of(p, *vehicle);
        auto const  taken = taken_seats(p, enter.vehicle);
        auto const  label = enter.seat.str();
        for(i16 i = 0; i < static_cast<i16>(seats.size()); i++)
        {
            auto const& seat   = seats[i];
            bool const  driver = seat.is(world::seat_flags_t::driver);
            if(taken.contains(i) || (enter.seat_index >= 0 ? i != enter.seat_index
                                     : label.empty()       ? !driver
                                                           : !iequals(seat.label, label)))
                continue;
            info->riding = {
                .vehicle = enter.vehicle,
                .seat    = i,
                .driver  = driver,
            };
            if(!info->is_remote())
                face_seat(p, enter.unit, *vehicle, i);
            cDebug(
                "Player {} takes seat {} of {}",
                info->player_idx,
                seat.label,
                enter.vehicle);
            return;
        }
    }

    /* The seat's exit animation plays out before the rider stands up */
    void exit_vehicle(Proxy& p, UnitExitVehicleEvent const& exit)
    {
        auto* info = p.template get<PlayerInfo>(exit.unit);
        if(!info || info->riding.vehicle == 0)
            return;
        /* A peer played its exit on its side already: out now */
        if(info->riding.exiting && info->is_remote() && !m_leaving.contains(exit.unit))
        {
            leave_vehicle(p, exit.unit);
            return;
        }
        if(info->riding.exiting)
            return;
        f32 const seconds = exit_length(p, *info);
        if(seconds <= 0.f)
        {
            leave_vehicle(p, exit.unit);
            return;
        }
        info->riding.exiting = true;
        m_leaving[exit.unit] =
            m_tick + static_cast<u64>(std::ceil(seconds * TickClock::rate));
    }

    /* How long the rider's graph plays the seat's exit for, 0 if none */
    f32 exit_length(Proxy& p, PlayerInfo const& info)
    {
        auto const* vehicle = p.template get<Model>(info.riding.vehicle);
        auto const* graph   = info.biped.anim_graph;
        auto const* seat    = vehicle ? seat_of(p, *vehicle, info.riding.seat) : nullptr;
        if(!graph || !seat)
            return 0.f;
        auto const& label = seat->label;
        auto const& magic =
            p.template subsystem<BlamFiles<halo_version>>().container.magic;
        auto units = graph->units.data(magic);
        auto anims = graph->animations.data(magic);
        if(!units.has_value() || !anims.has_value())
            return 0.f;
        for(auto const& unit : units.value())
        {
            if(unit.label.str() != label)
                continue;
            auto slots = unit.animations.data(magic);
            if(!slots.has_value() ||
               slots.value().size() <= blam::antr::unit::exit)
                return 0.f;
            i16 const index = slots.value()[blam::antr::unit::exit].animation;
            if(index < 0 || static_cast<size_t>(index) >= anims.value().size())
                return 0.f;
            auto const& clip = anims.value()[index];
            return static_cast<f32>(frame_count(clip)) / frame_rate(clip);
        }
        return 0.f;
    }

    /* Standing at the seat's entry point, else on the vehicle's left */
    void leave_vehicle(Proxy& p, u64 unit)
    {
        auto* info = p.template get<PlayerInfo>(unit);
        auto* cam  = p.template get<PlayerCamera>(unit);
        if(!info || !cam || info->riding.vehicle == 0)
            return;
        if(auto const* vehicle = p.template get<Model>(info->riding.vehicle))
        {
            Vecf3 feet;
            if(auto at = entry_point(p, *vehicle, info->riding.seat, cam->camera.position))
                feet = *at;
            else
            {
                Vecf3 left = vehicle->rotation * Vecf3{0.f, 1.f, 0.f};
                left.z     = 0.f;
                if(glm::dot(left, left) > 1e-6f)
                    left = glm::normalize(left);
                feet = vehicle->position + left * exit_distance;
            }
            cam->camera.position =
                feet + Vecf3{0.f, 0.f, info->biped.eye_height + .3f};
            /* A peer's player: the server's spot, which its owner is told of */
            if(info->is_remote() && !p.template subsystem<NetworkState>().replica)
            {
                GameEvent           ev{.type = GameEvent::PlayerTeleport};
                PlayerTeleportEvent move{
                    .entity_id = unit,
                    .position  = feet + Vecf3{0.f, 0.f, info->biped.height / 2 + .3f},
                };
                p.template subsystem<GameEventBus>().inject(ev, &move);
            }

            /* Out at the speed the vehicle was moving at that spot */
            auto const* physics =
                p.template get<ObjectPhysics>(info->riding.vehicle);
            auto* data = p.template get<PhysicsData>(unit);
            if(physics && data)
            {
                Vecf3 const centre =
                    vehicle->position +
                    vehicle->rotation *
                        (physics->mass_points
                             ? physics->mass_points->center_of_mass
                             : Vecf3{});
                data->launch =
                    physics->linear_velocity +
                    glm::cross(physics->angular_velocity, feet - centre);
            }
        }
        cDebug("Player {} leaves {}", info->player_idx, info->riding.vehicle);
        info->riding = {};
        if(auto* net = p.template get<NetworkInfo>(unit))
            net->changes.viewport = net->changes.transform = true;
    }

    static constexpr f32 vehicle_reach  = 6.f;  /* wu, from its origin: worth looking at its seats */
    static constexpr f32 seat_rise      = 1.2f; /* wu, how far above or below the feet an entry point may sit */
    static constexpr f32 ask_facing     = .7f;  /* cosine to a rider it is looked at within */
    static constexpr u64 ask_ticks      = 45;   /* how long a seat asked for is waited on */
    static constexpr f32 chase_height   = 1.2f;
    static constexpr f32 chase_distance = 3.5f;
    static constexpr f32 exit_distance  = 1.6f;

    /* Events from anyone (scripts, players), acted on with the proxy */
    std::vector<UnitEnterVehicleEvent> m_enters;
    std::vector<UnitExitVehicleEvent>  m_exits;
    std::map<u64, bool>                m_using;
    /* Halo 1's, by unit and model tag */
    std::map<std::pair<blam::tag_t const*, blam::tag_t const*>, world::vehicle_seats_t> m_seats;
    /* Riders playing their exit, and when they stand up */
    std::map<u64, u64> m_leaving; /*!< Tick the exit animation ends on */
    u64                m_tick{0};
    u32 m_seats_generation{0};
    blam::tag_t const* m_flag{nullptr}; /*!< Taken by the game type's rules, never offered */
    bool               m_flag_looked{false};

};

void alloc_gameplay(compo::EntityContainer& e)
{
    auto& gameplay = e.register_subsystem_inplace<Gameplay>();
    auto& game     = e.subsystem_cast<GameEventBus>();
    game.addEventFunction<UnitEnterVehicleEvent>(
        1024, [&gameplay](GameEvent&, UnitEnterVehicleEvent* enter) {
            gameplay.m_enters.push_back(*enter);
        });
    game.addEventFunction<UnitExitVehicleEvent>(
        1024, [&gameplay](GameEvent&, UnitExitVehicleEvent* exit) {
            gameplay.m_exits.push_back(*exit);
        });
}
