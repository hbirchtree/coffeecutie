#pragma once

#include "../components.h"
#include "seats.h"

#include <blam/common/vehicle.h>

#include <algorithm>
#include <array>
#include <limits>
#include <memory>
#include <optional>

/* Halo 2 and 3 vehicles, as Halo 1's systems ride and drive them */
namespace world {

/*! Tags hold some angles in degrees, others in radians */
inline f32 vehicle_angle(f32 angle)
{
    return std::abs(angle) > glm::two_pi<f32>() ? glm::radians(angle) : angle;
}

template<typename Map, typename Vehicle>
inline Vecf2 engine_times(Map const& map, Vehicle const& tag)
{
    auto const seats = map.span(tag.powered_seats);
    return seats.empty() ? Vecf2(0.f) : Vecf2(seats[0].driver_powerup_time, seats[0].driver_powerdown_time);
}

/*! What `body` meets the ground with: a tag's wheels and antigravity points.
 *  `markers_of` finds the bound markers of a name */
template<typename Map, typename Vehicle, typename Markers>
inline std::shared_ptr<MassPoints const> mass_points(
    Map const& map, Vehicle const& tag, ObjectPhysics const& body, Markers&& markers_of)
{
    Vecf2 const slope = tag.ground_maximum_slope;
    f32 const   scale = tag.gravity_scale;
    auto        out   = std::make_shared<MassPoints>(MassPoints{
                 .mass             = body.mass,
                 .radius           = tag.radius,
                 .center_of_mass   = body.center_of_mass,
                 .gravity_scale    = scale > 0.f ? scale : 1.f,
                 .ground_friction  = tag.ground_friction,
                 .ground_depth     = tag.ground_depth,
                 .ground_normal_k1 = slope.x,
                 .ground_normal_k0 = slope.y,
    });
    Vecf3 lo(std::numeric_limits<f32>::max()), hi(std::numeric_limits<f32>::lowest());
    /* As if its weight sat at the corners of a box around its hulls: lighter
     * to turn, a wheel's push would overshoot and shake it apart */
    if(body.collision)
    {
        for(auto const& node : body.collision->nodes)
            for(auto const& point : node.points)
            {
                lo = glm::min(lo, point);
                hi = glm::max(hi, point);
            }
        if(lo.x <= hi.x)
        {
            Vecf3 const size = (hi - lo) * (hi - lo) * (body.mass / 4.f);
            out->moments     = {size.y + size.z, size.x + size.z, size.x + size.y};
        }
    }
    for(auto const& point : map.span(tag.friction_points))
    {
        using flags_t      = blam::friction_point_flags_t;
        bool const powered = stl_types::any_flag_of(point.flags.value(), flags_t::powered);
        if(powered)
            out->powered.push_back({.traction = true});
        for(auto const& marker : markers_of(point.marker))
            out->points.push_back({
                .position = Vecf3(marker.transform[3]),
                .radius   = point.radius,
                .mass     = point.fraction_of_mass,
                .powered  = powered ? static_cast<i16>(out->powered.size() - 1) : i16(-1),
                .friction = point.friction_type.value() == blam::friction_type_t::forward
                                ? MassPoints::point_t::friction_t::forward
                                : MassPoints::point_t::friction_t::point,
            });
    }
    for(auto const& point : map.span(tag.anti_gravity_points))
    {
        out->powered.push_back({
            .antigrav      = true,
            .strength      = point.strength,
            .offset        = point.offset,
            .height        = point.height,
            .damp_fraction = point.damp_factor,
            .normal_k1     = point.normal_k1,
            .normal_k0     = point.normal_k0,
        });
        for(auto const& marker : markers_of(point.marker))
            out->points.push_back({
                .position = Vecf3(marker.transform[3]),
                .radius   = point.radius,
                .powered  = static_cast<i16>(out->powered.size() - 1),
            });
    }
    /* Halo 1's vehicles have spheres about the hull too, which keep one on
     * its side out of the ground; these at the hull's own corners */
    if(body.collision && lo.x <= hi.x)
    {
        Vecf3 const middle = (lo + hi) * .5f, half = glm::max((hi - lo) * .5f, Vecf3(.01f));
        /* As large as fits: past a sphere's centre the ground pushes it through */
        f32 const radius = std::clamp(std::min({half.x, half.y, half.z}) * .8f, .1f, .4f);
        /* Clear of the ground its wheels stand on */
        f32 floor = std::numeric_limits<f32>::lowest();
        bool const wheels = !map.span(tag.friction_points).empty();
        if(wheels)
            for(auto const& wheel : out->points)
                floor = std::max(floor, wheel.position.z + radius);
        std::vector<MassPoints::point_t> corners;
        for(u32 corner = 0; corner < 8; corner++)
        {
            Vecf3 const way = Vecf3(corner & 1 ? 1 : -1, corner & 2 ? 1 : -1, corner & 4 ? 1 : -1) / half;
            Vecf3       best = middle;
            for(auto const& node : body.collision->nodes)
                for(auto const& point : node.points)
                    if(glm::dot(point - middle, way) > glm::dot(best - middle, way))
                        best = point;
            Vecf3 const in = middle - best;
            if(glm::length(in) <= radius)
                continue;
            best += glm::normalize(in) * radius;
            best.z = std::max(best.z, floor);
            /* Slippery on wheels, or it hangs where it bottoms out */
            f32 const drag = wheels ? .15f : 1.f;
            corners.push_back({.position = best, .radius = radius, .parallel = drag, .perpendicular = drag});
        }
        out->points.insert(out->points.end(), corners.begin(), corners.end());
    }
    if(out->points.empty())
        return nullptr;
    /* Hovering ones have no ground values, but drag on it with their engine
     * off; my pick */
    if(out->ground_depth <= 0.f)
    {
        out->ground_friction  = .2f;
        out->ground_depth     = .1f;
        out->ground_normal_k1 = .7f;
        out->ground_normal_k0 = .5f;
    }
    return out;
}

/*! Hulls take in the tires, which its wheels' own springs hold up: drawn up
 *  to well clear of the ground, or they would carry it instead */
inline void clear_wheels(ObjectPhysics& body)
{
    if(!body.collision || !body.mass_points)
        return;
    f32 floor = std::numeric_limits<f32>::lowest();
    for(auto const& point : body.mass_points->points)
        if(point.powered >= 0 && body.mass_points->powered[static_cast<size_t>(point.powered)].traction)
            floor = std::max(floor, point.position.z - point.radius * .3f);
    auto hulls = std::make_shared<CollisionGeometry>(*body.collision);
    for(auto& node : hulls->nodes)
        for(auto& point : node.points)
            point.z = std::max(point.z, floor);
    body.collision = std::move(hulls);
}

/*! A vehicle tag's seats, with their chase cameras of type `Track` */
template<typename Track, typename Map, typename Vehicle, typename Markers>
inline std::shared_ptr<vehicle_seats_t const> vehicle_seats(
    Map const&                                 map,
    Vehicle const&                             tag,
    Markers&&                                  markers_of,
    std::array<std::vector<bound_marker_t>, 2> barrels,
    GameTag<blam::tag_class_t::weap> const&    gun)
{
    using tag_flags_t = blam::unit_seat_flags_t;
    auto       out    = std::make_shared<vehicle_seats_t>();
    auto const first  = [&](auto const& name) {
        auto const found = markers_of(name);
        return found.empty() ? std::nullopt : std::optional<bound_marker_t>(found.front());
    };
    if(barrels[1].empty())
        barrels[1] = barrels[0];
    for(auto const& seat : map.span(tag.seats))
    {
        tag_flags_t const flags = seat.flags;
        auto&             to    = out->emplace_back(vehicle_seat_t{
                           .label   = std::string(map.string(seat.seat_animation)),
                           .marker  = first(seat.seat_marker_name),
                           .entries = markers_of(seat.entry_marker_name),
                           .camera  = first(seat.camera_marker_name),
        });
        for(auto const& [has, means] : {
                std::pair{tag_flags_t::driver, seat_flags_t::driver},
                std::pair{tag_flags_t::gunner, seat_flags_t::gunner},
                std::pair{tag_flags_t::third_person_camera, seat_flags_t::chase},
                std::pair{tag_flags_t::allows_weapons, seat_flags_t::armed},
                std::pair{tag_flags_t::not_valid_without_driver, seat_flags_t::needs_driver}})
            if(stl_types::any_flag_of(flags, has))
                to.flags |= means;
        /* Boarding someone else's vehicle is not in yet */
        if(!stl_types::any_flag_of(flags, tag_flags_t::boarding_seat) &&
           !stl_types::any_flag_of(flags, tag_flags_t::invalid_for_player))
            to.flags |= seat_flags_t::offered;
        if(to.is(seat_flags_t::gunner))
        {
            to.gun     = gun;
            to.barrels = barrels;
        }
        if(f32 const reach = seat.entry_radius; reach > 0.f)
            to.reach = reach;
        if(Vecf2 const range = seat.pitch_range; range.x < range.y)
            to.pitch_range = range;
        for(auto const& ref : map.span(seat.camera_tracks))
        {
            if(auto const track = map.template get<Track>(ref))
                for(auto const& point : map.span(track->control_points))
                    to.track.push_back(point.position);
            break;
        }
    }
    return out->empty() ? nullptr : out;
}

} // namespace world
