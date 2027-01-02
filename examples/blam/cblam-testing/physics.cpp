#include "physics.h"

#include "caching/caching.h"
#include "coffee/core/CProfiling"
#include "components.h"
#include "data.h"
#include "render/map_marker.h"
#include "peripherals/stl/math.h"
#include "selected_version.h"
#include "ticks.h"
#include "types.h"

#include <unordered_map>
#include <coffee/core/debug/formatting.h>
#include <magic_enum/magic_enum.hpp>
#include <functional>

#if defined(FEATURE_ENABLE_BULLET3)

#include <BulletCollision/CollisionDispatch/btCollisionObject.h>
#include <BulletCollision/NarrowPhaseCollision/btRaycastCallback.h>
#include <BulletCollision/CollisionDispatch/btCollisionObjectWrapper.h>
#include <BulletCollision/CollisionDispatch/btCompoundCompoundCollisionAlgorithm.h>
#include <BulletCollision/CollisionDispatch/btManifoldResult.h>
#include <BulletCollision/CollisionShapes/btBvhTriangleMeshShape.h>
#include <BulletCollision/CollisionShapes/btCapsuleShape.h>
#include <glm/gtc/type_ptr.hpp>
#include <BulletCollision/CollisionShapes/btCollisionShape.h>
#include <BulletCollision/CollisionShapes/btConcaveShape.h>
#include <BulletCollision/CollisionShapes/btTriangleIndexVertexArray.h>
#include <BulletDynamics/Dynamics/btRigidBody.h>
#include <LinearMath/btQuaternion.h>
#include <LinearMath/btTransform.h>
#include <LinearMath/btVector3.h>
#include <btBulletDynamicsCommon.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <limits>
#include <memory>
#include <set>
#include <unordered_set>
#include <vector>

using namespace std::chrono;

/* Physics subsystem: maintains a Bullet dynamics world whose static
 * collision geometry is built from the active BSP section's collision
 * surface mesh (winged-edge → triangle soup → btBvhTriangleMeshShape).
 *
 * Two ray-query paths exist:
 *  1. Bullet rayTest against the baked BVH (this subsystem)
 *  2. BSPItem::raycast — native recursive walk of the solid-leaf BSP,
 *     zero preprocessing, usable even when physics is compiled out
 * On section load both are run over a validation ray grid and compared.
 */
/* A vehicle meets the world only through its mass points: spheres that sink
 * into the ground up to `ground_depth` like springs, hover on antigrav, and
 * grip along or across their forward axis. Halo's fractions are per 30 Hz
 * tick. Spring stiffness and the friction scale are tuning, not tag data. */
class MassPointAction : public btActionInterface
{
  public:
    /* A point's ground: how deep, which way out, and the world triangle */
    struct contact_t
    {
        f32                      depth;
        btVector3                normal;
        int                      triangle{-1};
        btCollisionObject const* object{nullptr};
    };

    /* What a ground triangle's material does to ground friction */
    void ground_scale(std::function<f32(btCollisionObject const*, int triangle)> scale)
    {
        m_ground_scale = std::move(scale);
    }

    MassPointAction(
        btRigidBody&                      body,
        std::shared_ptr<MassPoints const> data,
        std::optional<VehicleDrive>       drive)
        : m_body(body)
        , m_data(std::move(data))
        , m_drive(drive)
    {
        for(auto const& point : m_data->points)
        {
            /* A point smaller than a fall takes in a step would pass the
             * ground between looks (the cursed D20 spawners' 3 cm ones) */
            auto sphere = std::make_unique<btSphereShape>(std::max(point.radius, min_point_radius));
            auto probe  = std::make_unique<btCollisionObject>();
            probe->setCollisionShape(sphere.get());
            m_spheres.push_back(std::move(sphere));
            m_probes.push_back(std::move(probe));
            if(lifts(point))
                m_lifting++;
        }
        /* The points the vehicle rests on: those whose bottom is within
         * half the ground depth of the lowest */
        f32 lowest = std::numeric_limits<f32>::max();
        for(auto const& point : m_data->points)
            lowest = std::min(lowest, point.position.z - point.radius);
        for(auto const& point : m_data->points)
            m_supporting += point.position.z - point.radius <=
                            lowest + .5f * m_data->ground_depth;
        m_supporting = std::max<size_t>(m_supporting, 1);
    }

    /* Held for a few substeps, so a frame rate under the step rate doesn't
     * make the throttle stutter */
    void steer(f32 throttle, f32 strafe, btVector3 const& aim, f32 lift, bool brake, bool recorded)
    {
        m_climb      = std::clamp(lift, -1.f, 1.f);
        m_throttle   = std::clamp(throttle, -1.f, 1.f);
        m_strafe     = std::clamp(strafe, -1.f, 1.f);
        m_aim        = aim;
        m_handbrake  = brake;
        m_recorded   = recorded;
        m_input_left  = input_hold_steps;
        m_driver_left = driver_hold_steps;
    }

    void updateAction(btCollisionWorld* world, btScalar dt) override
    {
        /* A driver stays aboard through slow or late frames; their stick
         * only counts while fresh. Lift and handbrake need the driver, not
         * the input, or a banshee drops between frames. It lapses on a body
         * that is moved for us too, e.g. one a client drives, which the
         * engine's sound still reads */
        bool const was_driven = m_driver_left > 0;
        if(m_driver_left > 0)
            m_driver_left--;
        if(m_input_left > 0)
            m_input_left--;
        else
        {
            m_throttle = m_strafe = m_climb = 0.f;
            m_handbrake = false;
        }
        /* Flown, or its engine still running down, it never sleeps: asleep
         * mid-air nothing would lift it or let it fall */
        if(!m_body.isStaticOrKinematicObject() && m_drive && (was_driven || (m_lifting > 0 && m_power > 0.f)))
            m_body.activate();
        if(m_body.isStaticOrKinematicObject() || !m_body.isActive())
            return;
        /* A turret's gunner only turns it: nothing drives or lifts it, and
         * it holds its ground like a parked jeep */
        bool const driven = m_drive && was_driven &&
                            m_drive->type != VehicleDrive::turret;
        /* The driver's seat powers the engine up and down over the tag's
         * times: a hovercraft lifts off as it is boarded, settles when left */
        if(m_drive && m_lifting > 0)
        {
            f32 const seconds = driven ? m_drive->powerup : m_drive->powerdown;
            f32 const step    = seconds > 0.f ? dt / seconds : 1.f;
            m_power = std::clamp(m_power + (driven ? step : -step), 0.f, 1.f);
        } else
            m_power = 1.f;
        /* Wheels hold when parked or crawling, so no creeping down slopes;
         * a hovercraft has none to hold with */
        bool const wheeled = m_drive && (m_drive->type == VehicleDrive::human_jeep ||
                                         m_drive->type == VehicleDrive::human_tank);
        bool const idling =
            std::abs(m_throttle) <= stick_deadzone &&
            m_body.getLinearVelocity().length() < handbrake_speed;
        bool const rolling = driven && (!wheeled || (!m_braking && !idling));
        MassPoints const& data  = *m_data;
        btTransform const body  = m_body.getWorldTransform();
        btVector3 const   com   = to_bt(data.center_of_mass);
        f32 const         mass  = data.mass;
        f32 const         gravity = m_body.getGravity().length();

        struct touch_t
        {
            size_t    point;
            btVector3 at;
            f32       depth;
            btVector3 normal;
            f32       ground{1.f}; /*!< The surface's friction scale */
        };
        std::vector<touch_t> touches;
        m_depths.assign(data.points.size(), 0.f);
        m_heights.assign(data.points.size(), -1.f);
        m_slip = 0.f;
        for(size_t i = 0; i < data.points.size(); i++)
        {
            btVector3 const at = body * (to_bt(data.points[i].position) - com);
            /* Wheels and treads by a ray down their suspension, reaching past
             * the wheel so a hanging one knows how far the ground is; the
             * rest by sphere, to catch walls too */
            f32 const radius = data.points[i].radius;
            std::optional<contact_t> touch;
            if(traction(data.points[i]))
            {
                auto ground = wheel_contact(
                    world,
                    at,
                    radius + suspension_reach,
                    body.getBasis() * btVector3(0, 0, -1));
                m_heights[i] = ground ? ground->depth : -1.f;
                if(ground && ground->depth < radius)
                    touch = contact_t{radius - ground->depth, ground->normal, ground->triangle, ground->object};
            } else
                touch = deepest_contact(world, i, at);
            if(touch)
                touches.push_back({
                    i, at, touch->depth, touch->normal,
                    m_ground_scale ? m_ground_scale(touch->object, touch->triangle) : 1.f});
        }

        m_ground_impulse = btVector3(0, 0, 0);
        if(!touches.empty() && data.ground_depth > 0.f)
        {
            /* A spring per supporting point, each carrying its share and
             * settling a third into ground_depth, whatever the others do */
            f32 const count = static_cast<f32>(touches.size());
            f32 const share = mass / static_cast<f32>(m_supporting);
            f32 const stiffness =
                share * gravity / (ground_rest_fraction * data.ground_depth);
            f32 const damping =
                2.f * ground_damping_ratio * std::sqrt(stiffness * share);
            for(auto const& touch : touches)
            {
                auto const&     point = data.points[touch.point];
                btVector3 const rel   = touch.at - body.getOrigin();
                btVector3 const v     = m_body.getVelocityInLocalPoint(rel);
                f32 const       vn    = v.dot(touch.normal);
                f32 push = stiffness * touch.depth - damping * vn;
                /* Bottomed out: a stiff stop, damped so it doesn't bounce */
                if(touch.depth > data.ground_depth)
                    push += bottom_stiffness * stiffness *
                                (touch.depth - data.ground_depth) -
                            std::sqrt(bottom_stiffness) * damping *
                                std::min(vn, 0.f);
                /* No more than stops its fall and lifts it out in a step: a
                 * shallow spring hit fast would otherwise throw it */
                f32 const most =
                    std::min(share, borne(rel, touch.normal)) * (std::max(-vn, 0.f) + touch.depth / dt) / dt;
                push = std::clamp(push, 0.f, most);
                m_body.applyImpulse(touch.normal * (push * dt), rel);
                m_ground_impulse += touch.normal * (push * dt);

                /* ground_friction: slide fraction removed per 30 Hz tick */
                f32 const grip =
                    slope(touch.normal.z(), data.ground_normal_k0,
                          data.ground_normal_k1) *
                    (1.f - std::pow(1.f - std::clamp(data.ground_friction * touch.ground, 0.f, 1.f),
                                    halo_tick_rate * dt));
                bool const drives = traction(point);
                m_depths[touch.point] = touch.depth;
                if(drives)
                {
                    btVector3 axis = to_bt(point.forward);
                    if(steered(point))
                        axis = axis.rotate(to_bt(point.up), m_steering);
                    axis = body.getBasis() * axis;
                    btVector3 const slide =
                        v - touch.normal * v.dot(touch.normal);
                    m_slip = std::max(
                        m_slip,
                        f32((slide - axis * slide.dot(axis)).length()));
                }
                /* A hull point grips by the load on it, as friction goes:
                 * one grazing a slope as the body pitches doesn't drag
                 * like a wheel carrying its share */
                f32 const load = drives ? 1.f : std::clamp(push / (share * gravity), 0.f, 1.f);
                friction(
                    point,
                    body,
                    touch.normal,
                    v,
                    rel,
                    grip * load,
                    mass / count,
                    drives && steered(point) ? m_steering : 0.f,
                    (drives || m_lifting > 0) && rolling);
            }
        }

        /* The ground rolls it as if its weight sat ballast_drop lower: the
         * tag's mass points put a jeep high enough to topple on any bump */
        if(wheeled)
        {
            btVector3 const ahead = body.getBasis() * btVector3(1, 0, 0);
            btVector3 const turn =
                (body.getBasis() * btVector3(0, 0, ballast_drop)).cross(m_ground_impulse);
            m_body.applyTorqueImpulse(ahead * ahead.dot(turn));
        }
        if(driven)
            drive(touches, body, mass, gravity, dt);
        else
        {
            m_braking = false;
            m_speed = m_hover = 0.f;
        }

        for(size_t i = 0; i < data.points.size(); i++)
            if(lifts(data.points[i]))
                antigrav(world, i, body, com, mass, gravity, dt);

        /* Hovercraft keep level; a flying banshee holds its own attitude */
        if(m_lifting > 0 &&
           !(driven && m_drive->type == VehicleDrive::alien_fighter))
            level(btVector3(0, 0, 1), level_frequency, dt);
    }

    void debugDraw(btIDebugDraw*) override
    {
    }

    /* For animation and sound: what the last step saw */
    void state(ObjectPhysics::vehicle_t& out) const
    {
        out.ground_depth  = m_depths;
        out.ground_height = m_heights;
        out.steering     = m_steering;
        out.throttle     = m_throttle;
        out.slip         = m_slip;
    }

  private:
    std::function<f32(btCollisionObject const*, int)> m_ground_scale;
    template<typename Touches>
    void drive(
        Touches const&     touches,
        btTransform const& body,
        f32                mass,
        f32                gravity,
        f32                dt)
    {
        VehicleDrive const& d = *m_drive;
        btVector3 forward     = body.getBasis() * btVector3(1, 0, 0);
        forward.setZ(0.f);
        if(forward.length2() < 1e-6f)
            return;
        forward.normalize();
        btVector3 aim = m_aim;
        aim.setZ(0.f);
        aim = aim.length2() > 1e-6f ? aim.normalized() : forward;

        switch(d.type)
        {
        case VehicleDrive::human_jeep:
        case VehicleDrive::human_tank:
            return roll(touches, body, forward, aim, mass, dt);
        case VehicleDrive::alien_fighter:
            return fly(body, mass, gravity, dt);
        case VehicleDrive::human_plane:
            return soar(body, mass, gravity, dt);
        default:
            return hover(forward, aim, mass, dt);
        }
    }

    /* Accelerate, brake or coast toward `target` along `forward` */
    f32 accelerate(f32 speed, f32 target, f32 dt)
    {
        VehicleDrive const& d = *m_drive;
        m_braking = target * speed < 0.f && std::abs(speed) > .1f;
        if(m_braking)
            return std::clamp(
                -speed / dt, -d.deceleration_or_accel(), d.deceleration_or_accel());
        if(std::abs(target) <= std::abs(speed) && target * speed >= 0.f)
            return 0.f;
        return std::clamp(
            (target - speed) / dt, -d.acceleration, d.acceleration);
    }

    /* Jeeps steer front wheels toward the look; tanks turn their body */
    template<typename Touches>
    void roll(
        Touches const&     touches,
        btTransform const& body,
        btVector3 const&   forward,
        btVector3 const&   aim,
        f32                mass,
        f32                dt)
    {
        VehicleDrive const& d = *m_drive;
        /* Stick is throttle, look steers; reversed while backing up */
        f32 push   = std::abs(m_throttle) > stick_deadzone ? m_throttle : 0.f;
        f32 target = push >= 0.f ? push * d.forward_speed
                                 : push * d.reverse_speed;
        f32 const look =
            std::atan2(forward.cross(aim).z(), forward.dot(aim));
        f32 heading =
            look * (m_recorded ? 1.f : steer_gain) *
            (m_body.getLinearVelocity().dot(forward) < -.1f || target < 0.f
                 ? -1.f
                 : 1.f);
        /* A tank drives where the stick points from the view: hull turns
         * toward it, backing up when it points behind */
        if(d.type == VehicleDrive::human_tank)
        {
            btVector3 const right(aim.y(), -aim.x(), 0.f);
            btVector3       want = aim * m_throttle + right * m_strafe;
            push    = std::min(1.f, f32(want.length()));
            heading = 0.f;
            target  = 0.f;
            if(push > stick_deadzone)
            {
                want /= want.length();
                f32 const angle =
                    std::atan2(forward.cross(want).z(), forward.dot(want));
                m_reversing =
                    d.reverse_speed > 0.f &&
                    std::abs(angle) >
                        (m_reversing ? reverse_angle - .35f : reverse_angle);
                heading = m_reversing ? std::remainder(
                                            angle - glm::pi<f32>(),
                                            glm::two_pi<f32>())
                                      : angle;
                heading *= steer_gain;
                target = m_reversing ? -push * d.reverse_speed
                                     : push * d.forward_speed;
            }
        }

        btVector3 const velocity = m_body.getLinearVelocity();
        f32 const       speed    = velocity.dot(forward);
        f32             accel    = accelerate(speed, m_handbrake ? 0.f : target, dt);
        /* The handbrake locks the wheels */
        if(m_handbrake)
        {
            accel = std::clamp(-speed / dt, -d.deceleration_or_accel(), d.deceleration_or_accel());
            m_braking = m_handbrake && std::abs(speed) > .1f;
        }
        /* Its engine holds the pace up a slope, through the level push it
         * gets, as steep as climb_grade; past that it labours */
        btVector3 const heading3 = body.getBasis() * btVector3(1, 0, 0);
        f32 const       level    = std::max(f32(btVector3(heading3.x(), heading3.y(), 0.f).length()), .3f);
        f32 const       most     = climb_grade * m_body.getGravity().length();
        if(f32 const downhill = m_body.getGravity().dot(heading3) / level; accel * downhill < 0.f)
            accel -= std::clamp(downhill, -most, most);
        size_t          pushing  = 0;
        for(auto const& touch : touches)
            pushing += traction(m_data->points[touch.point]);
        /* Pushed at the height of the centre of mass: from the axles below
         * it, the push up a hill would lift the nose into a wheelie. A wheel
         * on ground too steep to grip pushes no better than it grips */
        btVector3 const up = body.getBasis() * btVector3(0, 0, 1);
        if(accel != 0.f)
            for(auto const& touch : touches)
                if(pushing && traction(m_data->points[touch.point]))
                {
                    btVector3 const rel = touch.at - body.getOrigin();
                    f32 const grip = slope(
                        touch.normal.z(), m_data->ground_normal_k0, m_data->ground_normal_k1);
                    m_body.applyImpulse(
                        forward * (mass * accel * grip * dt / pushing),
                        rel - up * rel.dot(up));
                }

        if(d.type == VehicleDrive::human_jeep)
        {
            /* Front wheels turn toward the heading at the tag's rate */
            f32 const want_turn = std::clamp(heading, -d.max_turn, d.max_turn);
            f32 const step = (d.turn_rate > 0.f ? d.turn_rate : 3.f) * dt;
            m_steering += std::clamp(want_turn - m_steering, -step, step);
            return;
        }
        turn_toward(heading, mass, dt);
    }

    /* Antigrav: face the look, push along the nose */
    void hover(btVector3 const& forward, btVector3 const& aim, f32 mass, f32 dt)
    {
        VehicleDrive const& d = *m_drive;
        f32 const heading =
            std::atan2(forward.cross(aim).z(), forward.dot(aim));
        /* Scout strafe/reverse speeds are hardcoded, not in the tag */
        bool const      scout   = d.type == VehicleDrive::alien_scout;
        f32 const       reverse = d.reverse_speed > 0.f ? d.reverse_speed
                                  : scout ? d.forward_speed * scout_reverse
                                          : 0.f;
        btVector3 const velocity = m_body.getLinearVelocity();
        f32 const       speed    = velocity.dot(forward);
        f32 const       target   = m_throttle >= 0.f
                                       ? m_throttle * d.forward_speed
                                       : m_throttle * reverse;
        /* Released: slow at half acceleration */
        f32 const slow = std::abs(m_throttle) <= stick_deadzone
                             ? .5f * d.acceleration
                         : m_throttle < 0.f && reverse <= 0.f
                             ? d.deceleration_or_accel()
                             : 0.f;
        f32 const accel =
            slow > 0.f ? std::clamp(-speed / dt, -slow, slow)
                       : accelerate(speed, target, dt);
        m_body.applyCentralImpulse(forward * (mass * accel * dt));

        /* Slide with the stick, otherwise resist sideways drift */
        btVector3 const right(forward.y(), -forward.x(), 0.f);
        f32 const       slide_speed =
            d.slide_speed > 0.f ? d.slide_speed
            : scout             ? d.forward_speed * scout_slide
                                : 0.f;
        f32 const side   = velocity.dot(right);
        f32 const want   = std::abs(m_strafe) > stick_deadzone
                               ? m_strafe * slide_speed
                               : 0.f;
        f32 const limit  = want != 0.f
                               ? (d.slide_acceleration > 0.f
                                      ? d.slide_acceleration
                                      : d.acceleration)
                               : hover_grip * std::abs(side);
        f32 const strafe = std::clamp((want - side) / dt, -limit, limit);
        m_body.applyCentralImpulse(right * (mass * strafe * dt));
        turn_toward(heading * 3.f, mass, dt);
    }

    /* Yaw rate toward `want`, no faster than the tag's turn rate */
    void turn_toward(f32 want, f32 mass, f32 dt)
    {
        VehicleDrive const& d = *m_drive;
        f32 const rate = d.turn_rate > 0.f && d.turn_rate < 10.f
                             ? std::max(d.turn_rate, default_yaw_rate)
                             : default_yaw_rate;
        want = std::clamp(want, -rate, rate);
        btVector3 const up(0, 0, 1);
        f32 const       yaw = m_body.getAngularVelocity().dot(up);
        f32 const       inertia =
            m_data->moments.z > 0.f ? m_data->moments.z : mass;
        m_body.applyTorqueImpulse(
            up * (inertia * (want - yaw) * std::min(1.f, 10.f * dt)));
    }

    /* Banshee flight: lift cancels gravity, nose follows the look */
    void fly(btTransform const& body, f32 mass, f32 gravity, f32 dt)
    {
        VehicleDrive const& d = *m_drive;
        m_body.applyCentralImpulse(btVector3(0, 0, mass * gravity * dt));

        /* Attitude: nose toward the aim, pitch held inside the tag's limit */
        btVector3 aim = m_aim.length2() > 1e-6f ? m_aim.normalized()
                                                : body.getBasis().getColumn(0);
        f32 const max_pitch =
            std::min(d.max_turn > 0.f ? d.max_turn : 1.f, max_flight_pitch);
        f32 const pitch = std::clamp(
            f32(std::asin(std::clamp(f32(aim.z()), -1.f, 1.f))),
            -max_pitch,
            max_pitch);
        btVector3 flat(aim.x(), aim.y(), 0.f);
        flat = flat.length2() > 1e-6f ? flat.normalized()
                                      : btVector3(body.getBasis().getColumn(0).x(),
                                                  body.getBasis().getColumn(0).y(),
                                                  0.f).normalized();
        btVector3 const nose = flat * std::cos(pitch) +
                               btVector3(0, 0, std::sin(pitch));
        /* Bank into the turn by how fast it is turning */
        f32 const yaw_rate = m_body.getAngularVelocity().z();
        f32 const bank =
            std::clamp(-yaw_rate * bank_per_yaw_rate, -max_bank, max_bank);
        btVector3 const side = btVector3(0, 0, 1).cross(nose).normalized();
        btVector3 const up_level = nose.cross(side).normalized();
        btVector3 const up = up_level.rotate(nose, bank);
        aim_attitude(body, nose, up, flight_frequency, dt);

        /* Speed along the nose, the rest of the velocity bled off */
        btVector3 const forward  = body.getBasis().getColumn(0);
        btVector3 const velocity = m_body.getLinearVelocity();
        f32 const       speed    = velocity.dot(forward);
        f32 const       target   = m_throttle >= 0.f
                                       ? m_throttle * d.forward_speed
                                       : m_throttle * d.reverse_speed;
        f32 const accel = accelerate(speed, target, dt);
        /* Let go of the stick, it slows to a hover */
        f32 const coast = std::abs(m_throttle) <= stick_deadzone
                              ? std::clamp(
                                    -speed / dt,
                                    -d.deceleration_or_accel(),
                                    d.deceleration_or_accel())
                              : accel;
        m_body.applyCentralImpulse(forward * (mass * coast * dt));
        btVector3 const slip = velocity - forward * speed;
        f32 const       grip = std::min(1.f, flight_grip * dt);
        m_body.applyCentralImpulse(slip * (-mass * grip));
        /* Let go of the stick, it also sinks slowly: pulled down against the
         * bleeds above, it settles at about coast_sink */
        if(std::abs(m_throttle) <= stick_deadzone)
            m_body.applyCentralImpulse(
                btVector3(0, 0, mass * grip * (-coast_sink_pull - f32(velocity.z()))));
    }

    /* A dropship, as a recording flies one: thrust toward the throttle's
     * speed, lift from airspeed and from a hover that fades as the thrust
     * rises. Jump raises the hover and brakes, crouch lowers it */
    void soar(btTransform const& body, f32 mass, f32 gravity, f32 dt)
    {
        VehicleDrive const& d     = *m_drive;
        f32 const           ticks = halo_tick_rate * dt;
        f32 const           top   = std::max(d.forward_speed, 1e-3f);
        f32 const           target =
            m_climb > 0.f ? 0.f : m_throttle * (m_throttle >= 0.f ? top : d.reverse_speed);
        m_braking       = std::abs(target) < std::abs(m_speed) || target * m_speed < 0.f;
        f32 const rate  = (m_braking ? d.deceleration_or_accel() : d.acceleration) * dt;
        m_speed += std::clamp(target - m_speed, -rate, rate);

        f32 const thrust = glm::pow(std::clamp(m_speed / top, 0.f, 1.f), 2.f);
        f32 const hold   = (m_climb < 0.f ? hover_low : m_climb > 0.f ? hover_high : hover_cruise) * (1.f - thrust);
        m_hover += std::clamp(hold - m_hover, -hover_rate * ticks, hover_rate * ticks);

        btVector3 const nose     = body.getBasis().getColumn(0);
        btVector3 const velocity = m_body.getLinearVelocity();
        f32 const       airspeed = velocity.dot(nose);
        f32 const       lift     = (std::abs(airspeed) / top * speed_lift + m_hover * hover_lift) * gravity;
        m_body.applyCentralImpulse(
            (nose * ((m_speed - airspeed) * thrust * plane_thrust * ticks) + body.getBasis().getColumn(2) * (lift * dt)) *
            mass);

        /* Lags the look, banked into a sideways slip so its lift turns it */
        btVector3 flat(m_aim.x(), m_aim.y(), 0.f);
        flat = flat.length2() > 1e-6f ? flat.normalized() : btVector3(nose.x(), nose.y(), 0.f).normalized();
        btVector3 const side(-flat.y(), flat.x(), 0.f);
        f32 const       pitch = std::clamp(
            std::asin(std::clamp(f32(m_aim.normalized().z()), -1.f, 1.f)), -max_flight_pitch, max_flight_pitch);
        btVector3 const ahead = flat * std::cos(pitch) + btVector3(0, 0, std::sin(pitch));
        f32 const       bank  = std::clamp(f32(velocity.dot(side)) * glm::half_pi<f32>() / top, -max_bank, max_bank);
        aim_attitude(body, ahead, ahead.cross(side).rotate(ahead, bank), plane_frequency, dt);
    }

    /* Damped spring turning the body to `nose` and `up` */
    void aim_attitude(
        btTransform const& body,
        btVector3 const&   nose,
        btVector3 const&   up,
        f32                frequency,
        f32                dt)
    {
        btMatrix3x3 const& basis = body.getBasis();
        btVector3 const error = basis.getColumn(0).cross(nose) +
                                basis.getColumn(2).cross(up);
        spring_torque(error, m_body.getAngularVelocity(), frequency, dt);
    }

    /* Rights the body toward `target` up, leaving its heading alone */
    void level(btVector3 const& target, f32 frequency, f32 dt)
    {
        btVector3 const up    = m_body.getWorldTransform().getBasis().getColumn(2);
        btVector3 const error = up.cross(target);
        btVector3       spin  = m_body.getAngularVelocity();
        spin -= target * spin.dot(target);
        spring_torque(error, spin, frequency, dt);
    }

    void spring_torque(
        btVector3 const& error, btVector3 const& spin, f32 frequency, f32 dt)
    {
        f32 const       w0 = glm::two_pi<f32>() * frequency;
        btVector3 const want =
            error * (w0 * w0) - spin * (2.f * attitude_damping * w0);
        btMatrix3x3 const inertia =
            m_body.getInvInertiaTensorWorld().inverse();
        m_body.applyTorqueImpulse(inertia * want * dt);
    }

    bool traction(MassPoints::point_t const& point) const
    {
        return point.powered >= 0 &&
               static_cast<size_t>(point.powered) < m_data->powered.size() &&
               m_data->powered[point.powered].traction;
    }

    /* Front wheels steer */
    bool steered(MassPoints::point_t const& point) const
    {
        return m_drive && m_drive->type == VehicleDrive::human_jeep &&
               point.position.x > m_data->center_of_mass.x;
    }

    static constexpr f32 ground_damping_ratio   = 0.9f;
    /* Stiffness past ground_depth, as a multiple of the spring's */
    static constexpr f32 bottom_stiffness       = 10.f;
    /* How far past a wheel its ray looks for the ground */
    static constexpr f32 suspension_reach       = .5f;
    /* Steepest slope, as rise over run, an engine climbs at its pace */
    static constexpr f32 climb_grade            = .7f;
    static constexpr f32 ballast_drop           = .2f; /* wu, see updateAction */
    static constexpr f32 ground_rest_fraction   = 1.f / 4.f;

  public:
    static constexpr f32 rest_depth_fraction = ground_rest_fraction;

  private:
    /* Firm enough that a landing settles instead of bouncing off */
    static constexpr f32 antigrav_damping_ratio = 0.6f;
    static constexpr f32 stick_deadzone         = .15f;
    /* Substeps (120 Hz) a driver's input stays fresh, and the driver aboard */
    static constexpr u32 input_hold_steps       = 12;
    static constexpr u32 driver_hold_steps      = 240;
    static constexpr f32 reverse_angle          = 1.9f; /* rad, ~110 deg */
    static constexpr f32 handbrake_speed        = .5f; /* wu/s */
    static constexpr f32 static_slide           = .3f; /* wu/s */
    /* Wheel angle per radian of look off the nose */
    static constexpr f32 steer_gain             = 2.5f;
    static constexpr f32 level_frequency        = .8f;  /* Hz */
    static constexpr f32 flight_frequency       = 1.2f; /* Hz */
    /* A plane's: as its recordings fly (hover_* and lifts, per tick) */
    static constexpr f32 plane_frequency        = .35f; /* Hz */
    static constexpr f32 plane_thrust           = .05f;
    static constexpr f32 hover_low              = .25f;
    static constexpr f32 hover_cruise           = .75f;
    static constexpr f32 hover_high             = 1.f;
    static constexpr f32 hover_rate             = .05f;
    static constexpr f32 hover_lift             = 1.3f;
    static constexpr f32 speed_lift             = 1.05f;
    static constexpr f32 attitude_damping       = .9f;
    static constexpr f32 max_flight_pitch       = 1.2f; /* rad */
    static constexpr f32 max_bank               = .6f;  /* rad */
    static constexpr f32 bank_per_yaw_rate      = .35f; /* rad per rad/s */
    static constexpr f32 flight_grip            = 2.f;  /* 1/s */
    static constexpr f32 halo_tick_rate         = 30.f; /* Hz */
    static constexpr f32 hover_grip             = 3.f;  /* 1/s */
    static constexpr f32 coast_sink_pull        = 1.4f; /* wu/s; a banshee let go sinks at ~.3, my pick */
    /* Of forward speed, for a scout's tag-less strafe and reverse */
    static constexpr f32 scout_slide            = .9f;
    static constexpr f32 scout_reverse          = .9f;
    static constexpr f32 default_yaw_rate       = 1.5f; /* rad/s */

    static btVector3 to_bt(Vecf3 const& v)
    {
        return {v.x, v.y, v.z};
    }

    static f32 slope(f32 normal_z, f32 k0, f32 k1)
    {
        if(k1 <= k0)
            return normal_z >= k1 ? 1.f : 0.f;
        return std::clamp((normal_z - k0) / (k1 - k0), 0.f, 1.f);
    }

    bool lifts(MassPoints::point_t const& point) const
    {
        return point.powered >= 0 &&
               static_cast<size_t>(point.powered) < m_data->powered.size() &&
               m_data->powered[point.powered].antigrav &&
               m_data->powered[point.powered].height > 0.f;
    }

    /* How far below `at` the ground is along `down`, within `reach`, and
     * its normal */
    std::optional<contact_t> wheel_contact(
        btCollisionWorld* world,
        btVector3 const&  at,
        f32               reach,
        btVector3 const&  down) const
    {
        btVector3 const to = at + down * reach;
        /* Not off what the body is still inside of and let out of: a
         * warthog dropped by a pelican would spring off its hull */
        struct ray_t : btCollisionWorld::ClosestRayResultCallback
        {
            btRigidBody const* self{};
            int                triangle{-1};
            using ClosestRayResultCallback::ClosestRayResultCallback;
            bool needsCollision(btBroadphaseProxy* proxy) const override
            {
                return ClosestRayResultCallback::needsCollision(proxy) &&
                       self->checkCollideWith(static_cast<btCollisionObject const*>(proxy->m_clientObject));
            }
            btScalar addSingleResult(btCollisionWorld::LocalRayResult& hit, bool normal_in_world) override
            {
                triangle = hit.m_localShapeInfo ? hit.m_localShapeInfo->m_triangleIndex : -1;
                return ClosestRayResultCallback::addSingleResult(hit, normal_in_world);
            }
        } ground(at, to);
        ground.self                  = &m_body;
        ground.m_collisionFilterMask = btBroadphaseProxy::StaticFilter;
        world->rayTest(at, to, ground);
        if(!ground.hasHit())
            return std::nullopt;
        return contact_t{
            reach * ground.m_closestHitFraction,
            ground.m_hitNormalWorld.normalized(),
            ground.triangle,
            ground.m_collisionObject};
    }

    /* Deepest overlap of point i with the static world: depth and the
     * normal out of the world */
    std::optional<contact_t> deepest_contact(
        btCollisionWorld* world, size_t i, btVector3 const& at)
    {
        struct deepest_t : btCollisionWorld::ContactResultCallback
        {
            btCollisionObject const* self{};
            btRigidBody const*       owner{};
            f32                      depth{0.f};
            btVector3                normal{0, 0, 1};
            int                      triangle{-1};
            btCollisionObject const* object{nullptr};

            /* Not riders, which sit in the hull taking no contacts */
            bool needsCollision(btBroadphaseProxy* proxy) const override
            {
                auto const* other = static_cast<btCollisionObject const*>(proxy->m_clientObject);
                return ContactResultCallback::needsCollision(proxy) && owner->checkCollideWith(other) &&
                       other->hasContactResponse();
            }

            btScalar addSingleResult(
                btManifoldPoint&                cp,
                btCollisionObjectWrapper const* a,
                int,
                int index0,
                btCollisionObjectWrapper const* b,
                int,
                int index1) override
            {
                f32 const d = -cp.getDistance();
                if(d <= depth)
                    return 0;
                depth  = d;
                bool const ours = a->getCollisionObject() == self;
                normal   = ours ? cp.m_normalWorldOnB : -cp.m_normalWorldOnB;
                triangle = ours ? index1 : index0;
                object   = (ours ? b : a)->getCollisionObject();
                return 0;
            }
        } deepest;
        btTransform transform;
        transform.setIdentity();
        transform.setOrigin(at);
        m_probes[i]->setWorldTransform(transform);
        deepest.self                  = m_probes[i].get();
        deepest.owner                 = &m_body;
        deepest.m_collisionFilterGroup = btBroadphaseProxy::DefaultFilter;
        deepest.m_collisionFilterMask  = btBroadphaseProxy::StaticFilter;
        world->contactTest(m_probes[i].get(), deepest);
        if(deepest.depth <= 0.f)
            return std::nullopt;
        return contact_t{deepest.depth, deepest.normal.normalized(), deepest.triangle, deepest.object};
    }

    /* The mass a push at `rel` along `way` meets: far out it mostly turns
     * the body, and a push for more than that flings it round (phantoms) */
    f32 borne(btVector3 const& rel, btVector3 const& way) const
    {
        return 1.f / m_body.computeImpulseDenominator(m_body.getCenterOfMassPosition() + rel, way);
    }

    /* Coulomb friction, split along the point's friction axis */
    void friction(
        MassPoints::point_t const& point,
        btTransform const&         body,
        btVector3 const&           normal,
        btVector3 const&           v,
        btVector3 const&           rel,
        f32                        grip,
        f32                        whole,
        f32                        steering,
        bool                       rolling)
    {
        btVector3 const slip = v - normal * v.dot(normal);
        /* Hold when barely sliding and not rolling */
        if(!rolling && grip > 0.f && slip.length() < static_slide)
            grip = 1.f;
        /* Takes `fraction` of this point's share of the slide out */
        auto oppose = [&](btVector3 const& component, f32 fraction) {
            f32 const speed = component.length();
            if(speed < 1e-5f || fraction <= 0.f)
                return;
            f32 const share = std::min(whole, borne(rel, component / speed));
            m_body.applyImpulse(
                component * (-share * std::min(fraction, 1.f)), rel);
            m_ground_impulse += component * (-share * std::min(fraction, 1.f));
        };
        if(point.friction == MassPoints::point_t::friction_t::point && !rolling)
        {
            oppose(slip, grip * point.parallel);
            return;
        }
        /* A driven tread rolls along the body like a wheel */
        btVector3 axis =
            point.friction == MassPoints::point_t::friction_t::point ||
                    point.friction == MassPoints::point_t::friction_t::forward
                ? to_bt(point.forward)
            : point.friction == MassPoints::point_t::friction_t::up
                ? to_bt(point.up)
                : to_bt(point.up).cross(to_bt(point.forward));
        if(steering != 0.f)
            axis = axis.rotate(to_bt(point.up), steering);
        axis = body.getBasis() * axis;
        axis -= normal * axis.dot(normal);
        if(axis.length2() < 1e-6f)
        {
            oppose(slip, grip * point.perpendicular);
            return;
        }
        axis.normalize();
        btVector3 const along = axis * slip.dot(axis);
        if(!rolling)
            oppose(along, grip * point.parallel);
        oppose(slip - along, grip * point.perpendicular);
    }

    /* Lift that fades out at `height` above the ground, sharing the
     * vehicle's weight between the lifting points */
    void antigrav(
        btCollisionWorld*  world,
        size_t             i,
        btTransform const& body,
        btVector3 const&   com,
        f32                mass,
        f32                gravity,
        f32                dt)
    {
        auto const& point   = m_data->points[i];
        auto const& powered = m_data->powered[point.powered];
        btVector3 const at  = body * (to_bt(point.position) - com);
        /* The height is the sphere's clearance, from its underside: a
         * Wraith's hull would be in the ground were it from the centre */
        btVector3 const from =
            at + btVector3(0, 0, -(point.radius + powered.offset));
        btVector3 const to = from - btVector3(0, 0, powered.height);
        btCollisionWorld::ClosestRayResultCallback ground(from, to);
        ground.m_collisionFilterMask = btBroadphaseProxy::StaticFilter;
        world->rayTest(from, to, ground);
        if(!ground.hasHit())
            return;
        f32 const height    = ground.m_closestHitFraction * powered.height;
        f32 const share     = mass / static_cast<f32>(m_lifting);
        f32 const stiffness = powered.strength * share * gravity /
                              powered.height;
        btVector3 const rel = at - body.getOrigin();
        f32 const       vz  = m_body.getVelocityInLocalPoint(rel).z();
        f32 lift = m_power * stiffness * (powered.height - height) -
                   2.f * antigrav_damping_ratio *
                       std::sqrt(stiffness * share) * vz;
        lift *= slope(
            ground.m_hitNormalWorld.z(), powered.normal_k0, powered.normal_k1);
        if(lift > 0.f)
            m_body.applyImpulse(btVector3(0, 0, lift * dt), rel);
    }

    btRigidBody&                                    m_body;
    std::shared_ptr<MassPoints const>               m_data;
    std::vector<std::unique_ptr<btSphereShape>>     m_spheres;
    std::vector<std::unique_ptr<btCollisionObject>> m_probes;
    size_t                                          m_lifting{0};
    std::optional<VehicleDrive>                     m_drive;
    f32                                             m_throttle{0.f};
    btVector3                                       m_aim{1, 0, 0};
    u32                                             m_input_left{0};
    u32                                             m_driver_left{0};
    f32                                             m_steering{0.f};
    f32                                             m_strafe{0.f};
    f32                                             m_climb{0.f};
    f32                                             m_speed{0.f}; /* A plane's, sought by its throttle */
    f32                                             m_hover{0.f};
    f32                                             m_power{0.f}; /* The engine's, 0..1 */
    bool                                            m_braking{false};
    bool                                            m_handbrake{false};
    bool                                            m_recorded{false};
    bool                                            m_reversing{false};
    std::vector<f32>                                m_depths;
    static constexpr f32                            min_point_radius = .15f; /* wu; stock tags have .22 and up */
    size_t                                          m_supporting{0};
    btVector3                                       m_ground_impulse{0, 0, 0};
    std::vector<f32>                                m_heights;
    f32                                             m_slip{0.f};
};

/* Damped spring turning an item's +X (its tip) toward world up */
class TipUpAction : public btActionInterface
{
  public:
    TipUpAction(btRigidBody& body, f32 frequency)
        : m_body(body)
        , m_frequency(frequency)
    {
    }

    void updateAction(btCollisionWorld*, btScalar dt) override
    {
        btVector3 const up(0, 0, 1);
        btVector3 const tip =
            m_body.getWorldTransform().getBasis().getColumn(0);
        btVector3 spin = m_body.getAngularVelocity();
        spin -= up * spin.dot(up);
        f32 const       w0   = glm::two_pi<f32>() * m_frequency;
        btVector3 const want = tip.cross(up) * (w0 * w0) -
                               spin * (2.f * damping * w0);
        m_body.applyTorqueImpulse(
            m_body.getInvInertiaTensorWorld().inverse() * want * dt);
    }

    void debugDraw(btIDebugDraw*) override
    {
    }

  private:
    static constexpr f32 damping = .7f;

    btRigidBody& m_body;
    f32          m_frequency;
};

template<typename V>
using PhysicsManifest = compo::SubsystemManifest<
    type_list_t<
        DebugDraw,
        Model,
        ObjectPhysics,
        PhysicsData,
        PlayerCamera,
        const PlayerInfo,
        const NetworkInfo,
        const AnimationPlayback,
        const BipedStatus>,
    type_list_t<const BSPCache<V>, DebugMarkers, const LoadingStatus>,
    empty_list_t>;

template<typename V>
struct PhysicsSystem
    : compo::RestrictedSubsystem<PhysicsSystem<V>, PhysicsManifest<V>>
{
    using type  = PhysicsSystem<V>;
    using Proxy = compo::proxy_of<PhysicsManifest<V>>;

    using contact_list_t = std::vector<btPersistentManifold const*>;

    /* Counts the comings and goings of contacts, for what is kept of them */
    struct dispatcher_t : btCollisionDispatcher
    {
        using btCollisionDispatcher::btCollisionDispatcher;

        btPersistentManifold* getNewManifold(btCollisionObject const* a, btCollisionObject const* b) override
        {
            revision++;
            return btCollisionDispatcher::getNewManifold(a, b);
        }
        void releaseManifold(btPersistentManifold* manifold) override
        {
            revision++;
            btCollisionDispatcher::releaseManifold(manifold);
        }

        u32 revision{0};
    };

    /* A body's hulls, and for an actor the pill other actors and the level
     * meet, as in Halo: in a crowd, those hulls are most of the step */
    struct hulls_t : btCompoundShape
    {
        static constexpr int tag = 0x70696c6c;

        hulls_t()
        {
            setUserIndex2(tag);
        }
        static hulls_t* of(btCollisionShape* shape)
        {
            return shape && shape->isCompound() && shape->getUserIndex2() == tag ? static_cast<hulls_t*>(shape) : nullptr;
        }
        /* Null for what meets everything by its hulls: players, vehicles, the dead */
        static hulls_t const* pill_of(btCollisionObjectWrapper const* wrap)
        {
            auto const* shape = of(const_cast<btCollisionShape*>(wrap->getCollisionShape()));
            return shape && shape->radius > 0.f && !shape->lying ? shape : nullptr;
        }

        f32       radius{0.f};
        btVector3 low{0, 0, 0}, high{0, 0, 0}; /* the middles of its ends */
        std::unique_ptr<btCapsuleShapeZ> pill; /* the same, for the level */
        bool      lying{false};
    };

    /* Two pills: the one contact where they are nearest, worked out directly */
    struct pill_pair_t : btCollisionAlgorithm
    {
        pill_pair_t(
            btCollisionAlgorithmConstructionInfo const& ci,
            btCollisionObjectWrapper const*             a,
            btCollisionObjectWrapper const*             b) :
            btCollisionAlgorithm(ci), manifold(ci.m_manifold), owned(!ci.m_manifold)
        {
            if(owned)
                manifold = m_dispatcher->getNewManifold(a->getCollisionObject(), b->getCollisionObject());
        }
        ~pill_pair_t() override
        {
            if(owned)
                m_dispatcher->releaseManifold(manifold);
        }

        void processCollision(
            btCollisionObjectWrapper const* wa,
            btCollisionObjectWrapper const* wb,
            btDispatcherInfo const&,
            btManifoldResult* out) override
        {
            auto const* a = hulls_t::pill_of(wa);
            auto const* b = hulls_t::pill_of(wb);
            if(!a || !b)
                return;
            out->setPersistentManifold(manifold);
            btVector3 const a0 = wa->getWorldTransform() * a->low, a1 = wa->getWorldTransform() * a->high;
            btVector3 const b0 = wb->getWorldTransform() * b->low, b1 = wb->getWorldTransform() * b->high;
            /* Both upright: level with each other over what heights they
             * share, else end to end */
            btScalar const lo = btMax(a0.z(), b0.z()), hi = btMin(a1.z(), b1.z());
            btVector3      pa = a0, pb = b0;
            if(lo <= hi)
                pa.setZ((lo + hi) * .5f), pb.setZ((lo + hi) * .5f);
            else if(a0.z() > b1.z())
                pb = b1;
            else
                pa = a1;
            btVector3 const apart  = pa - pb;
            btScalar const  away   = apart.length();
            btScalar const  gap    = away - a->radius - b->radius;
            /* One in the other: pushed apart along a fixed way */
            btVector3 const normal = away > SIMD_EPSILON ? apart / away : btVector3(1, 0, 0);
            if(gap < manifold->getContactBreakingThreshold() + out->m_closestPointDistanceThreshold)
                out->addContactPoint(normal, pb + normal * b->radius, gap);
            if(owned)
                out->refreshContactPoints();
        }
        btScalar calculateTimeOfImpact(
            btCollisionObject*, btCollisionObject*, btDispatcherInfo const&, btManifoldResult*) override
        {
            return 1.f;
        }
        void getAllContactManifolds(btManifoldArray& manifolds) override
        {
            if(owned)
                manifolds.push_back(manifold);
        }

        btPersistentManifold* manifold;
        bool                  owned;
    };

    struct pill_pairs_t : btCollisionAlgorithmCreateFunc
    {
        btCollisionAlgorithmCreateFunc* otherwise{nullptr};

        btCollisionAlgorithm* CreateCollisionAlgorithm(
            btCollisionAlgorithmConstructionInfo& ci,
            btCollisionObjectWrapper const*       a,
            btCollisionObjectWrapper const*       b) override
        {
            if(!hulls_t::pill_of(a) || !hulls_t::pill_of(b))
                return otherwise->CreateCollisionAlgorithm(ci, a, b);
            return new(ci.m_dispatcher1->allocateCollisionAlgorithm(sizeof(pill_pair_t))) pill_pair_t(ci, a, b);
        }
    };

    /* A pill on the level's triangles */
    struct pill_ground_t : btCollisionAlgorithm
    {
        pill_ground_t(
            btCollisionAlgorithmConstructionInfo const& ci,
            btCollisionObjectWrapper const*             a,
            btCollisionObjectWrapper const*             b,
            ebtDispatcherQueryType                      query) :
            btCollisionAlgorithm(ci)
        {
            bool const  first  = hulls_t::pill_of(a) != nullptr;
            auto const* walker = first ? a : b;
            btTransform const              at = placed(*walker);
            btCollisionObjectWrapper const pill(walker, hulls_t::pill_of(walker)->pill.get(), walker->getCollisionObject(), at, -1, 0);
            touching = m_dispatcher->findAlgorithm(first ? &pill : a, first ? b : &pill, ci.m_manifold, query);
        }
        ~pill_ground_t() override
        {
            touching->~btCollisionAlgorithm();
            m_dispatcher->freeCollisionAlgorithm(touching);
        }

        static btTransform placed(btCollisionObjectWrapper const& walker)
        {
            auto const* hulls = hulls_t::pill_of(&walker);
            return walker.getWorldTransform() * btTransform(btQuaternion::getIdentity(), (hulls->low + hulls->high) * .5f);
        }

        void processCollision(
            btCollisionObjectWrapper const* a,
            btCollisionObjectWrapper const* b,
            btDispatcherInfo const&         info,
            btManifoldResult*               out) override
        {
            bool const  first  = hulls_t::pill_of(a) != nullptr;
            auto const* walker = first ? a : b;
            if(!hulls_t::pill_of(walker))
                return;
            btTransform const              at = placed(*walker);
            btCollisionObjectWrapper const pill(walker, hulls_t::pill_of(walker)->pill.get(), walker->getCollisionObject(), at, -1, 0);
            bool const  lead = out->getBody0Internal() == walker->getCollisionObject();
            auto const* was  = lead ? out->getBody0Wrap() : out->getBody1Wrap();
            lead ? out->setBody0Wrap(&pill) : out->setBody1Wrap(&pill);
            touching->processCollision(first ? &pill : a, first ? b : &pill, info, out);
            lead ? out->setBody0Wrap(was) : out->setBody1Wrap(was);
        }
        btScalar calculateTimeOfImpact(
            btCollisionObject*, btCollisionObject*, btDispatcherInfo const&, btManifoldResult*) override
        {
            return 1.f;
        }
        void getAllContactManifolds(btManifoldArray& manifolds) override
        {
            touching->getAllContactManifolds(manifolds);
        }

        btCollisionAlgorithm* touching{nullptr};
    };

    struct pill_grounds_t : btCollisionAlgorithmCreateFunc
    {
        btCollisionAlgorithmCreateFunc* otherwise{nullptr};
        ebtDispatcherQueryType          query{BT_CONTACT_POINT_ALGORITHMS};

        btCollisionAlgorithm* CreateCollisionAlgorithm(
            btCollisionAlgorithmConstructionInfo& ci,
            btCollisionObjectWrapper const*       a,
            btCollisionObjectWrapper const*       b) override
        {
            if(!hulls_t::pill_of(a) && !hulls_t::pill_of(b))
                return otherwise->CreateCollisionAlgorithm(ci, a, b);
            return new(ci.m_dispatcher1->allocateCollisionAlgorithm(sizeof(pill_ground_t))) pill_ground_t(ci, a, b, query);
        }
    };

    PhysicsSystem()
    {
        /* After everything that moves bodies or asks the world questions;
         * PhysicsStep and PhysicsApply follow */
        this->priority = 3069;
        m_config       = std::make_unique<btDefaultCollisionConfiguration>();
        m_dispatcher = std::make_unique<dispatcher_t>(m_config.get());
        constexpr int compound = COMPOUND_SHAPE_PROXYTYPE;
        m_pills.otherwise      = m_config->getCollisionAlgorithmCreateFunc(compound, compound);
        m_pills_near.otherwise = m_config->getClosestPointsAlgorithmCreateFunc(compound, compound);
        m_dispatcher->registerCollisionCreateFunc(compound, compound, &m_pills);
        m_dispatcher->registerClosestPointsCreateFunc(compound, compound, &m_pills_near);
        constexpr int level = TRIANGLE_MESH_SHAPE_PROXYTYPE;
        for(size_t i = 0; i < 2; i++)
        {
            int const a = i ? level : compound, b = i ? compound : level;
            m_grounds[i].otherwise      = m_config->getCollisionAlgorithmCreateFunc(a, b);
            m_grounds_near[i].otherwise = m_config->getClosestPointsAlgorithmCreateFunc(a, b);
            m_grounds_near[i].query     = BT_CLOSEST_POINT_ALGORITHMS;
            m_dispatcher->registerCollisionCreateFunc(a, b, &m_grounds[i]);
            m_dispatcher->registerClosestPointsCreateFunc(a, b, &m_grounds_near[i]);
        }
        m_broadphase = std::make_unique<btDbvtBroadphase>();
        m_solver     = std::make_unique<btSequentialImpulseConstraintSolver>();
        m_world      = std::make_unique<btDiscreteDynamicsWorld>(
            m_dispatcher.get(),
            m_broadphase.get(),
            m_solver.get(),
            m_config.get());
        /* Halo's gravity: 9.81 m/s^2 with a world unit of 10 ft */
        m_world->setGravity(btVector3(0, 0, -halo_gravity));
        m_world->getPairCache()->setOverlapFilterCallback(&m_pair_filter);
        gContactAddedCallback = deck_contact;
        gCompoundChildShapePairCallback         = pieces_meet;
        gCompoundCompoundChildShapePairCallback = pieces_meet;
        m_world_basis.setIdentity();
        m_world_basis.setRotation(
            btQuaternion(btVector3(1, 0, 0), stl_types::math::pi / 2));
    }

    void start_restricted(Proxy& p, compo::time_point const& t)
    {
        using namespace std::chrono_literals;

        BSPCache<V> const*   bsp_cache;
        LoadingStatus const* loading;
        p.subsystem(bsp_cache);
        p.subsystem(loading);

        auto ticks      = m_ticks->take();
        m_frame_seconds = static_cast<f32>(ticks.size()) * TickClock::tick_seconds;
        m_blast_queue->poll();
        if(loading->loading)
        {
            m_blasts.clear();
            return;
        }
        /* The world changes only with the ticks, so frames between them,
         * however many, leave the next step what it would have had */
        if(ticks.empty())
            return;
        auto const blasts = std::exchange(m_blasts, {});

        if(std::exchange(m_reset_holders, false))
            for(auto holder : p.template select<PhysicsData>())
                holder.template get<PhysicsData>().grabbed = 0;

        /* Rebuild on section change, but also retry while no world mesh
         * exists yet — the BSP cache is populated asynchronously after the
         * subsystem starts, and single-BSP maps never switch sections. */
        bool needs_rebuild = bsp_cache->active_section != m_built_section;
        if(!needs_rebuild && !m_world_body)
            needs_rebuild = find_section_item(*bsp_cache) != nullptr;
        /* Another game's map brings its own ground */
        if(needs_rebuild && loading->loaded_map == LoadingStatus::loaded)
            rebuild_world(*bsp_cache);

        /* Without ground, new bodies would fall through the map */
        if(has_ground(*bsp_cache))
        {
            reconcile_player_bodies(p);
            reconcile_object_bodies(p, true);
            lay_down_corpses(p);
            pose_hulls(p);
            for(auto const& blast : blasts)
                push(blast);
        }

        // Simulate when there is anything in the world: the Halo BSP body,
        // streamed RS2 region bodies, or the debug probe. Gating solely on
        // m_world_body froze RS2-only sessions (no Halo map) — no step and
        // no probe/debug marker update.
        if(!m_world_body && m_bodies.empty() && !m_probe_body)
            return;

        separate_released();
        if(std::exchange(m_reorder, false))
            reorder_world();
        f32 const seconds =
            static_cast<f32>(ticks.size()) * TickClock::tick_seconds;
        /* The camera moved once this frame: what it holds is carried there
         * over all the time this frame's ticks cover */
        carry_grabbed(p, seconds);
        follow_scales(p);
        m_pending = std::move(ticks);
        m_pending_velocities = std::exchange(m_tick_velocities, {});
        m_stepped = seconds;
    }

    /* The frame's ticks, run by PhysicsStep: Bullet and this subsystem's
     * own state only, so it can run beside the frame's drawing */
    void step()
    {
        auto const ticks      = std::exchange(m_pending, {});
        auto const velocities = std::exchange(m_pending_velocities, {});
        u32 const  steps      = static_cast<u32>(ticks.size()) * steps_per_tick;
        u32        step_no    = 0;
        u32        tick_no    = 0;
        for(auto const& tick : ticks)
        {
            for(auto const& velocity : velocities)
                if(velocity.tick == tick_no)
                    set_linear_velocity(velocity);
            tick_no++;
            for(u32 step = 0; step < steps_per_tick; step++)
            {
                glide(static_cast<f32>(++step_no) / static_cast<f32>(steps));
                m_before_step.clear();
                m_item_from.clear();
                for(auto const& [_, body] : m_bodies)
                    if(body.world_body && body.world_body->getInvMass() > 0.f &&
                       body.world_body->isActive())
                    {
                        m_before_step[body.world_body.get()] =
                            body.world_body->getLinearVelocity();
                        if(body.group == Physics::BodyCreationShape::Item && body.world_body->isActive())
                            m_item_from[body.world_body.get()] =
                                body.world_body->getWorldTransform().getOrigin();
                    }
                /* One 60 Hz step a step: four 120 Hz substeps cost twice
                 * the frame for nothing a walking crowd needs */
                m_world->stepSimulation(step_seconds, 1, step_seconds);
                m_steps++;
                report_impacts();
                bleed_carried();
                hold_walkers_off_steep();
                unstick();
                lift_sunk_walkers();
                stop_tunnelled_items();
            }
            record_bipeds(tick.tick);
        }
    }

    /* What the steps moved, into the components; run by PhysicsApply once
     * the frame is drawn */
    template<class P>
    void apply(P& p)
    {
        if(m_stepped <= 0.f)
            return;
        f32 const seconds = std::exchange(m_stepped, 0.f);
        for(auto& impact : std::exchange(m_impacts, {}))
        {
            Physics::Event event{Physics::Event::Impact};
            m_bus->process(event, &impact);
        }
        m_glides.clear();
        reconcile_object_bodies(p);
        report_struck(seconds);

        /* Sensor overlaps (trigger volumes): narrowphase still generates
         * contact manifolds for CF_NO_CONTACT_RESPONSE bodies, the solver
         * just skips them — report any touching pair involving a sensor.
         * Entity ids ride on btCollisionObject::userPointer; bodies
         * without one (world mesh, probe) are ignored. */
        if(m_bus)
        {
            auto* dispatcher = m_world->getDispatcher();
            for(int i = 0; i < dispatcher->getNumManifolds(); ++i)
            {
                btPersistentManifold* manifold =
                    dispatcher->getManifoldByIndexInternal(i);
                if(manifold->getNumContacts() == 0)
                    continue;
                btCollisionObject const* a = manifold->getBody0();
                btCollisionObject const* b = manifold->getBody1();
                if(((a->getCollisionFlags() | b->getCollisionFlags()) &
                    btCollisionObject::CF_NO_CONTACT_RESPONSE) == 0)
                    continue;
                u64 id_a =
                    u64(reinterpret_cast<uintptr_t>(a->getUserPointer()));
                u64 id_b =
                    u64(reinterpret_cast<uintptr_t>(b->getUserPointer()));
                if(!id_a || !id_b)
                    continue;
                Physics::Event   event{Physics::Event::Overlap};
                Physics::Overlap overlap{id_a, id_b};
                m_bus->process(event, &overlap);
            }
        }

        if(m_probe_body)
            update_probe_marker(p);

        if(m_probe_body && m_frame < 600 && (m_frame % 60) == 0)
        {
            auto const& org = m_probe_body->getWorldTransform().getOrigin();
            cDebug(
                "physics: probe sphere at ({:.2f}, {:.2f}, {:.2f}){}",
                org.x(),
                org.y(),
                org.z(),
                m_probe_body->isActive() ? "" : " [settled]");
        }

        do
        {
            DebugMarkers* markers;
            p.subsystem(markers);
            if(!markers->available())
                break;
            m_markers = markers;
            markers->map();
            draw_hulls(p, *markers);
            for(auto& [entity, body] : m_bodies)
            {
                DebugDraw* debug = p.template get<DebugDraw>(entity);
                if(!debug || !body.child_bones.empty())
                    continue;
                if(!body.debug_slot.valid())
                {
                    body.debug_slot = markers->acquire_strip(16);
                    if(!body.debug_slot.valid())
                        continue;
                    debug->data.arrays = {
                        .count  = body.debug_slot.vert_count,
                        .offset = body.debug_slot.vert_offset,
                    };
                    debug->color_ptr = body.debug_slot.color_idx;
                }
                btRigidBody* rigid_body = body.world_body.get();
                btVector3    min, max;
                rigid_body->getAabb(min, max);
                auto const box = DebugMarkers::box_vertices(
                    {min.x(), min.y(), min.z()}, {max.x(), max.y(), max.z()});
                markers->put_strip(
                    body.debug_slot.vert_offset,
                    body.debug_slot.color_idx,
                    box,
                    Vecf3{1.f, .5f, 0.f});
            }
            markers->unmap();
        } while(false);

        for(auto const& player_ : p.template select<PlayerCamera>())
        {
            auto          player = player_;
            PlayerCamera& camera = player.template get<PlayerCamera>();
            auto          info   = p.template get<PlayerInfo>(player.id());
            /* A rider's eye is its seat's, set where it rides */
            if(!info || !info->mode.physics || info->riding.vehicle != 0 ||
               (info->is_remote() && !info->mode.simulated))
                continue;
            auto phys_it = m_bodies.find(player.id());
            if(phys_it == m_bodies.end())
                continue;
            entity_body& phys = (*phys_it).second;
            btVector3&   origin =
                phys.world_body->getWorldTransform().getOrigin();
            camera.camera.position = {
                origin.x(),
                origin.y(),
                origin.z() + info->eye_offset(),
            };
        }

        for(auto const& [entity, _] : m_player_bodies)
        {
            PhysicsData* data = p.template get<PhysicsData>(entity);
            auto         it   = m_bodies.find(entity);
            if(!data || it == m_bodies.end())
                continue;
            auto const& origin =
                it->second.world_body->getWorldTransform().getOrigin();
            data->position = {origin.x(), origin.y(), origin.z()};
            data->grounded = on_ground(*it->second.world_body, true);
            data->walking  = walking_of(it->second);
            auto const& v  = it->second.world_body->getLinearVelocity();
            data->moving   = {v.x(), v.y(), v.z()};
            data->deck     = it->second.deck;
        }
        for(auto const& [entity, _] : m_object_bodies)
        {
            auto* physics = p.template get<ObjectPhysics>(entity);
            auto  it      = m_bodies.find(entity);
            if(physics && physics->upright && it != m_bodies.end())
            {
                physics->grounded = on_ground(*it->second.world_body, false);
                physics->walking  = walking_of(it->second);
            }
        }

        m_frame++;
    }

    /* Bullet's broadphase and solver keep an order made by everything done
     * to them before: a restored world starts over in one made by what it
     * holds, so its steps go the same way after any history */
    void reorder_world()
    {
        struct entry_t
        {
            btCollisionObject* object;
            int                group;
            int                mask;
            u64                id;
            btVector3          low;
            btVector3          gravity;
        };
        std::vector<entry_t> objects;
        auto&                array = m_world->getCollisionObjectArray();
        for(int i = 0; i < array.size(); i++)
        {
            btCollisionObject* object = array[i];
            btVector3          low, high;
            object->getCollisionShape()->getAabb(object->getWorldTransform(), low, high);
            auto const* handle = object->getBroadphaseHandle();
            objects.push_back({
                .object = object,
                .group  = handle ? handle->m_collisionFilterGroup : 1,
                .mask   = handle ? handle->m_collisionFilterMask : -1,
                .id     = u64(reinterpret_cast<uintptr_t>(object->getUserPointer())),
                .low    = low,
                .gravity = btRigidBody::upcast(object) ? btRigidBody::upcast(object)->getGravity() : btVector3(0, 0, 0),
            });
        }
        /* Entity ids keep their order across runs; what has none, by where it is */
        std::sort(objects.begin(), objects.end(), [](entry_t const& a, entry_t const& b) {
            if(a.id != b.id)
                return a.id < b.id;
            return std::tie(a.low.x(), a.low.y(), a.low.z()) < std::tie(b.low.x(), b.low.y(), b.low.z());
        });
        for(auto const& entry : objects)
            if(auto* rigid = btRigidBody::upcast(entry.object))
                m_world->removeRigidBody(rigid);
            else
                m_world->removeCollisionObject(entry.object);
        auto broadphase = std::make_unique<btDbvtBroadphase>();
        m_world->setBroadphase(broadphase.get());
        m_broadphase = std::move(broadphase);
        m_world->getPairCache()->setOverlapFilterCallback(&m_pair_filter);
        m_solver->reset();
        for(auto const& entry : objects)
            if(auto* rigid = btRigidBody::upcast(entry.object))
            {
                /* Adding sets the world's gravity on it: fliers keep their own */
                m_world->addRigidBody(rigid, entry.group, entry.mask);
                rigid->setGravity(entry.gravity);
            } else
                m_world->addCollisionObject(entry.object, entry.group, entry.mask);
    }

    /* Which way a biped under this camera faces, about +Z */
    static f32 camera_yaw(PlayerCamera const& camera)
    {
        Vecf3 const forward = glm::transpose(Matf3(camera.rotation)) *
                              Vecf3{0.f, 0.f, -1.f};
        return std::atan2(forward.y, forward.x);
    }

    /* Bodies follow biped_in_play(). A local seat in physics mode drives
     * its camera with a dynamic body; anyone else gets a kinematic one that
     * follows their camera, so collisions happen where bipeds are drawn. */
    void reconcile_player_bodies(Proxy& p)
    {
        std::set<u64> live;
        for(auto player : p.template select<
                          PlayerCamera,
                          PlayerInfo,
                          NetworkInfo,
                          PhysicsData>())
        {
            auto [camera, info, net, data] = player.components();
            if(!biped_shown(info, camera, net))
                continue;
            u64 const  id     = player.id();
            /* Riders: hittable in the seat, but don't collide */
            bool const riding = info.riding.vehicle != 0;
            bool const kinematic = riding || info.suspended ||
                                   (info.is_remote() && !info.mode.simulated) ||
                                   !info.mode.physics;
            auto const shape = info.biped;
            live.insert(id);

            auto existing = m_player_bodies.find(id);
            if(existing == m_player_bodies.end() ||
               existing->second.kinematic != kinematic ||
               existing->second.riding != info.riding.vehicle ||
               existing->second.shape != shape || !m_bodies.contains(id))
            {
                Vecf3 const origin = kinematic
                                         ? camera.camera.position -
                                               Vecf3{0, 0, info.eye_offset()}
                                         : camera.camera.position +
                                               Vecf3{0, 0, shape.spawn_lift()};
                /* The coll model, posed by the animation; the capsule is
                 * only for bipeds without one */
                bool const hulls = static_cast<bool>(shape.collision);
                create_body(Physics::BodyCreationShape{
                    .entity_id = id,
                    /* The capsule's height is its cylinder, between the caps */
                    .scale =
                        {shape.radius,
                         0,
                         std::max(shape.height - 2 * shape.radius, 0.f)},
                    .position  = origin,
                    .mass      = kinematic ? 0.f : 1.f,
                    .shape     = hulls ? Physics::BodyCreationShape::Hulls
                                       : Physics::BodyCreationShape::Capsule,
                    .group     = Physics::BodyCreationShape::Character,
                    .kinematic = kinematic,
                    .lock      = {.rotation = true},
                    .hulls     = shape.collision,
                    /* Hull points are from the feet; the origin is mid-body */
                    .offset    = {0, 0, -shape.height / 2},
                    .yaw       = camera_yaw(camera),
                    .posed     = hulls,
                    .max_slope = shape.max_slope,
                    /* A crowd of bots by their hulls is most of the step */
                    .pill      = info.bot ? Vecf2{shape.radius, shape.height} : Vecf2{},
                });
                /* Out of a seat inside the hull: it passes through what it
                 * overlaps until clear, instead of being shot out */
                if(existing != m_player_bodies.end() && existing->second.riding && !riding)
                    m_released.emplace_back(id, existing->second.riding);
                m_player_bodies[id] = {
                    .kinematic = kinematic, .riding = info.riding.vehicle, .shape = shape};
                m_ray_sets_stale = true;
                if(riding && m_bodies.contains(id))
                {
                    auto& rider = *m_bodies.at(id).world_body;
                    rider.setCollisionFlags(
                        rider.getCollisionFlags() |
                        btCollisionObject::CF_NO_CONTACT_RESPONSE);
                } else if(info.is_remote() && m_bodies.contains(id))
                {
                    /* Where its owner was a round trip ago: what it touches
                     * there has moved on. Its owner pushes objects, this
                     * copy only meets other players */
                    using filter = btBroadphaseProxy::CollisionFilterGroups;
                    auto& lagged = *m_bodies.at(id).world_body;
                    m_world->removeRigidBody(&lagged);
                    m_world->addRigidBody(
                        &lagged,
                        filter::CharacterFilter,
                        filter::AllFilter ^ filter::DebrisFilter ^ filter::DefaultFilter);
                }
                data.physics_id     = id;
                data.enabled        = true;
                data.kinematic      = kinematic;
                data.position       = origin;
                if(auto launch = std::exchange(data.launch, std::nullopt);
                   launch && !kinematic && m_bodies.contains(id))
                {
                    auto& body = m_bodies.at(id);
                    body.world_body->setLinearVelocity(
                        btVector3(launch->x, launch->y, launch->z));
                    body.carried = btVector3(launch->x, launch->y, 0.f);
                }
            } else if(riding)
            {
                if(auto const* model = p.template get<Model>(id))
                    seat_body(id, *model, shape);
            } else if(kinematic)
                move_kinematic(
                    id,
                    camera.camera.position - Vecf3{0, 0, info.eye_offset()},
                    shape.collision ? std::optional(camera_yaw(camera))
                                    : std::nullopt,
                    info.is_remote());
            else if(shape.collision)
                face(id, camera_yaw(camera));
        }

        for(auto it = m_player_bodies.begin(); it != m_player_bodies.end();)
        {
            if(live.contains(it->first))
            {
                ++it;
                continue;
            }
            remove_body(it->first);
            if(PhysicsData* data = p.template get<PhysicsData>(it->first))
                data->enabled = data->kinematic = false;
            it = m_player_bodies.erase(it);
            m_ray_sets_stale = true;
        }
    }

    /* A script's rider sits inside its vehicle's hull, and would shove it */
    /* Riders push nothing, but bullets still find them */
    void seated(u64 id, u64 vehicle)
    {
        if(vehicle)
            m_seated[id] = vehicle;
        else
            m_seated.erase(id);
    }

    static void seat_contact(btRigidBody& body, bool seated)
    {
        int const flags = seated ? body.getCollisionFlags() | btCollisionObject::CF_NO_CONTACT_RESPONSE
                                 : body.getCollisionFlags() & ~btCollisionObject::CF_NO_CONTACT_RESPONSE;
        if(flags != body.getCollisionFlags())
            body.setCollisionFlags(flags);
    }

    /* World objects with an ObjectPhysics get one body each. Simulated
     * ones carry their Model along; followers are carried by it. */
    template<class P>
    void reconcile_object_bodies(P& p, bool glide = false)
    {
        using Shape = Physics::BodyCreationShape;
        std::set<u64> live, frozen;
        for(auto object : p.template select<Model, ObjectPhysics>())
        {
            auto [model, physics] = object.components();
            u64 const  id         = object.id();
            bool const moves      = physics.mass > 0.f;
            bool const follower =
                moves && (physics.authority == ObjectPhysics::Follower || physics.scripted);
            if(physics.recorded)
                m_recorded.insert(id);
            else
                m_recorded.erase(id);
            if(physics.scripted)
                m_scripted.insert(id);
            else if(m_scripted.erase(id))
            {
                auto const seat = m_seated.find(id);
                m_released.emplace_back(id, seat != m_seated.end() ? seat->second : 0);
            }
            auto const section = m_object_sections.find(id);
            bool const simulated =
                section != m_object_sections.end() &&
                section->second == m_built_section;
            /* Settled in another section: waits there, as sections overlap
             * and its spot may lie in this one's space too */
            if(moves && !simulated && section != m_object_sections.end() &&
               glm::length(physics.linear_velocity) < .5f)
            {
                frozen.insert(id);
                continue;
            }
            /* A flyer may be placed in mid-air, with no ground under it */
            bool const flies = physics.drive && (physics.drive->type == VehicleDrive::alien_fighter ||
                                                 physics.drive->type == VehicleDrive::human_plane);
            if(moves && !simulated &&
               (!in_active_section(model.position) || (!flies && !grounded(model.position))))
                continue;
            if(moves && section != m_object_sections.end())
                section->second = m_built_section;
            live.insert(id);
            /* Bodies with a phys tag turn about its centre of mass */
            Vecf3 const com = physics.mass_points
                                  ? physics.mass_points->center_of_mass
                                  : physics.center_of_mass;
            auto existing = m_object_bodies.find(id);
            if(std::exchange(physics.teleported, false) && existing != m_object_bodies.end())
            {
                remove_body(id);
                m_object_bodies.erase(existing);
                existing = m_object_bodies.end();
            }
            if(existing == m_object_bodies.end() ||
               existing->second != physics.authority)
            {
                m_object_bodies[id]   = physics.authority;
                m_object_sections[id] = m_built_section;
                Shape::shape_t shape =
                    /* Vehicles without a phys tag stand still, hulls and all */
                    physics.collision ? (moves || physics.drive || physics.animated ? Shape::Hulls : Shape::Mesh)
                    : physics.radius > 0.f ? Shape::Sphere
                                           : Shape::Box;
                create_body(Shape{
                    .entity_id = id,
                    .scale     = shape == Shape::Sphere
                                     ? Vecf3(physics.radius)
                                     : physics.half_extents,
                    .position  = model.position + model.rotation * com,
                    .mass      = follower ? 0.f : physics.mass,
                    .shape     = shape,
                    .group     = physics.item          ? Shape::Item
                                 : physics.passes_bipeds ? Shape::Swarm
                                 : physics.upright     ? Shape::Character
                                 : physics.mass_points ? Shape::Grounded
                                 : moves               ? Shape::Vehicle
                                                       : Shape::AnyGroup,
                    .kinematic = follower,
                    .lock      = {.rotation = physics.upright},
                    .hulls     = physics.collision,
                    .offset    = physics.mass_points ? -com : physics.center - com,
                    .rotation  = model.rotation,
                    .mass_points = physics.mass_points,
                    .drive       = physics.drive,
                    .posed       = physics.upright || physics.animated,
                    .max_slope   = physics.upright ? physics.max_slope : 0.f,
                    .tip_up      = physics.tip_up,
                    .set_down    = glm::length(physics.linear_velocity) < .01f,
                    .pill        = physics.upright ? physics.pill : Vecf2{},
                });
                /* Nothing drives it, so it has to stop on its own */
                if(physics.upright && m_bodies.contains(id))
                    m_bodies.at(id).world_body->setFriction(1.f);
                /* A flier hangs where it is until it moves itself */
                if(physics.upright && physics.flying && m_bodies.contains(id))
                {
                    auto& flier = *m_bodies.at(id).world_body;
                    flier.setFlags(flier.getFlags() | BT_DISABLE_WORLD_GRAVITY);
                    flier.setGravity(btVector3(0, 0, 0));
                    m_flyers.insert(id);
                }
                if(m_bodies.contains(id))
                {
                    auto& body = *m_bodies.at(id).world_body;
                    seat_contact(body, physics.seated || !physics.collideable);
                    seated(id, physics.seated && physics.collideable ? physics.seated_in : 0);
                    if(physics.friction >= 0.f)
                        body.setFriction(physics.friction);
                    if(physics.restitution >= 0.f)
                        body.setRestitution(physics.restitution);
                }
                /* Thrown by an effect, or the motion of the body it replaces */
                if(moves && !follower && m_bodies.contains(id))
                {
                    auto&       body = *m_bodies.at(id).world_body;
                    auto const& v    = physics.linear_velocity;
                    auto const& w    = physics.angular_velocity;
                    body.setLinearVelocity(btVector3(v.x, v.y, v.z));
                    body.setAngularVelocity(btVector3(w.x, w.y, w.z));
                    /* An upright body walks its own way at once: thrown, it
                     * carries the throw until it bleeds off */
                    if(body.getAngularFactor().length2() == 0.f)
                        m_bodies.at(id).carried = btVector3(v.x, v.y, 0.f);
                    /* Placed at rest: asleep until something touches it */
                    if(physics.sleeping)
                        body.setActivationState(ISLAND_SLEEPING);
                }
                continue;
            }
            if(!moves)
                continue;
            auto it = m_bodies.find(id);
            if(it == m_bodies.end())
                continue;
            btRigidBody& body = *it->second.world_body;
            seat_contact(body, physics.seated || !physics.collideable);
            seated(id, physics.seated && physics.collideable ? physics.seated_in : 0);
            if(follower)
            {
                btTransform transform;
                transform.setRotation(btQuaternion(
                    model.rotation.x,
                    model.rotation.y,
                    model.rotation.z,
                    model.rotation.w));
                Vecf3 const origin = model.position + model.rotation * com;
                transform.setOrigin(btVector3(origin.x, origin.y, origin.z));
                if(glide && !physics.sleeping)
                    m_glides[id] = {body.getWorldTransform(), transform};
                else
                    body.setWorldTransform(transform);
                /* A body a script moves keeps the velocity of that motion,
                 * so what it is let go with is how its carrier flew, not
                 * what it had before it was picked up */
                if(physics.scripted && m_frame_seconds > 0.f)
                {
                    auto const last = m_carried_at.find(id);
                    if(last != m_carried_at.end() && glm::distance(origin, last->second) < deck_leap)
                        physics.linear_velocity = (origin - last->second) / m_frame_seconds;
                    m_carried_at[id] = origin;
                }
                /* Moving as its simulator says, so a deck carries what
                 * stands on it */
                auto const& lin = physics.linear_velocity;
                auto const& ang = physics.angular_velocity;
                body.setLinearVelocity(btVector3(lin.x, lin.y, lin.z));
                body.setAngularVelocity(btVector3(ang.x, ang.y, ang.z));
                /* At rest it needs no contacts worked out every step */
                int const state =
                    physics.sleeping ? ISLAND_SLEEPING : DISABLE_DEACTIVATION;
                if(body.getActivationState() != state)
                    body.forceActivationState(state);
                continue;
            }
            /* Before a step nothing has moved since the last one wrote the
             * models, and the interpolator has drawn over them since */
            if(glide)
                continue;
            physics.sleeping = !body.isActive();
            if(physics.sleeping)
            {
                physics.linear_velocity = physics.angular_velocity = {};
                continue;
            }
            auto to_vec = [](btVector3 const& v) {
                return Vecf3{v.x(), v.y(), v.z()};
            };
            physics.linear_velocity  = to_vec(body.getLinearVelocity());
            physics.angular_velocity = to_vec(body.getAngularVelocity());
            if(it->second.action)
                it->second.action->state(physics.vehicle);
            btTransform const& transform = body.getWorldTransform();
            btQuaternion const rotation  = transform.getRotation();
            /* Upright bodies never turn; what faces them is the model's */
            if(!physics.upright)
                model.rotation =
                    Quatf(rotation.w(), rotation.x(), rotation.y(), rotation.z());
            model.position =
                to_vec(transform.getOrigin()) - model.rotation * com;
            model.update_matrix();
        }

        for(auto it = m_object_bodies.begin(); it != m_object_bodies.end();)
        {
            if(live.contains(it->first))
            {
                ++it;
                continue;
            }
            remove_body(it->first);
            if(!frozen.contains(it->first))
                m_object_sections.erase(it->first);
            m_carried_at.erase(it->first);
            it = m_object_bodies.erase(it);
        }
    }

    static btTransform camera_transform(Physics::Grab const& grab)
    {
        Quatf const& to_world = grab.to_world;
        btTransform  transform;
        transform.setRotation(
            btQuaternion(to_world.x, to_world.y, to_world.z, to_world.w));
        transform.setOrigin(
            btVector3(grab.origin.x, grab.origin.y, grab.origin.z));
        return transform;
    }

    /* Swap a body between simulated and carried: Bullet wants it out of the
     * world while its mass and flags change */
    void set_carried(u64 entity_id, bool carried, f32 mass)
    {
        auto&        body  = m_bodies.at(entity_id);
        btRigidBody& rigid = *body.world_body;
        m_world->removeRigidBody(&rigid);
        btVector3 inertia(0, 0, 0);
        if(carried)
        {
            rigid.setMassProps(0.f, inertia);
            rigid.setCollisionFlags(
                rigid.getCollisionFlags() |
                btCollisionObject::CF_KINEMATIC_OBJECT);
            rigid.setActivationState(DISABLE_DEACTIVATION);
        } else
        {
            if(body.mass_points)
                inertia = btVector3(
                    body.mass_points->moments.x,
                    body.mass_points->moments.y,
                    body.mass_points->moments.z);
            else
                body.world_shape->calculateLocalInertia(mass, inertia);
            rigid.setMassProps(mass, inertia);
            rigid.setCollisionFlags(
                rigid.getCollisionFlags() &
                ~btCollisionObject::CF_KINEMATIC_OBJECT);
            /* Held still, it ran up sleep time; don't let it nap mid-air */
            rigid.forceActivationState(ACTIVE_TAG);
            rigid.setDeactivationTime(0.f);
        }
        rigid.updateInertiaTensor();
        add_to_world(rigid, body.group);
    }

    /* The first thing along the view, if it is a moving object this peer
     * simulates */
    std::optional<u64> pick(Proxy& p, Physics::Grab const& grab)
    {
        Vecf3 const     forward  = grab.to_world * Vecf3{0.f, 0.f, -1.f};
        Vecf3 const     end      = grab.origin + forward * grab_range;
        btVector3 const from(grab.origin.x, grab.origin.y, grab.origin.z);
        btVector3 const to(end.x, end.y, end.z);
        btCollisionWorld::AllHitsRayResultCallback hits(from, to);
        /* Items only accept the world and each other; the cursor sees all */
        hits.m_collisionFilterGroup = btBroadphaseProxy::AllFilter;
        m_world->rayTest(from, to, hits);
        std::optional<u64> nearest;
        f32                nearest_t = 2.f;
        for(int i = 0; i < hits.m_collisionObjects.size(); i++)
        {
            u64 const id = u64(reinterpret_cast<uintptr_t>(
                hits.m_collisionObjects[i]->getUserPointer()));
            /* Flycam sits inside its own biped's hulls */
            if(id == grab.entity_id || hits.m_hitFractions[i] >= nearest_t)
                continue;
            nearest_t = hits.m_hitFractions[i];
            nearest   = id;
        }
        if(!nearest)
            return std::nullopt;
        auto const* physics = p.template get<ObjectPhysics>(*nearest);
        if(!physics || physics->mass <= 0.f ||
           physics->authority != ObjectPhysics::Simulated)
            return std::nullopt;
        return nearest;
    }

    /* Holders show what they carry in PhysicsData, and listeners hear
     * when it changes */
    void announce_hold(
        Proxy&           p,
        u64              holder,
        u64              object,
        bool             held,
        btVector3 const& velocity = {0, 0, 0})
    {
        cDebug("physics: {} {} {}", holder, held ? "grabbed" : "dropped", object);
        if(auto* data = p.template get<PhysicsData>(holder))
            data->grabbed = held ? object : 0;
        if(!m_bus)
            return;
        if(held)
        {
            Physics::Event   event{Physics::Event::Grabbed};
            Physics::Grabbed grabbed{.holder = holder, .object = object};
            m_bus->process(event, &grabbed);
            return;
        }
        Physics::Event   event{Physics::Event::Dropped};
        Physics::Dropped dropped{
            .holder   = holder,
            .object   = object,
            .velocity = {velocity.x(), velocity.y(), velocity.z()},
        };
        m_bus->process(event, &dropped);
    }

    /* `moved_over`: seconds the holder's latest move spans, 0 if it has
     * already been carried there */
    void carry_grabbed(Proxy& p, f32 moved_over)
    {
        for(auto it = m_grab_requests.begin(); it != m_grab_requests.end();)
        {
            Physics::Grab const& grab    = it->second;
            auto                 carried = m_grabs.find(grab.entity_id);
            if(carried != m_grabs.end() &&
               !m_bodies.contains(carried->second.object))
            {
                announce_hold(p, grab.entity_id, carried->second.object, false);
                carried = m_grabs.erase(carried);
            }

            if(grab.held && carried == m_grabs.end())
            {
                if(auto object = pick(p, grab))
                {
                    set_carried(*object, true, 0.f);
                    m_grabs[grab.entity_id] = {
                        .object   = *object,
                        .relative = camera_transform(grab).inverse() *
                                    m_bodies.at(*object)
                                        .world_body->getWorldTransform(),
                    };
                    announce_hold(p, grab.entity_id, *object, true);
                }
            } else if(grab.held)
            {
                if(moved_over > 0.f)
                    edit_carried(p, grab, carried->second, moved_over);
                btRigidBody& rigid =
                    *m_bodies.at(carried->second.object).world_body;
                btTransform target =
                    camera_transform(grab) * carried->second.relative;
                /* A biped is carried standing, turning only about +Z */
                if(!m_bodies.at(carried->second.object).child_bones.empty())
                {
                    btVector3 const x = target.getBasis().getColumn(0);
                    target.setRotation(btQuaternion(
                        btVector3(0, 0, 1), std::atan2(x.y(), x.x())));
                }
                if(moved_over > 0.f)
                    carried->second.velocity =
                        (target.getOrigin() -
                         rigid.getWorldTransform().getOrigin()) /
                        moved_over;
                rigid.setWorldTransform(target);
            } else if(carried != m_grabs.end())
            {
                u64 const   object  = carried->second.object;
                auto const* physics = p.template get<ObjectPhysics>(object);
                set_carried(object, false, physics ? physics->mass : 1.f);
                /* Let go mid-swing, it keeps going */
                m_bodies.at(object).world_body->setLinearVelocity(
                    carried->second.velocity);
                announce_hold(
                    p, grab.entity_id, object, false, carried->second.velocity);
                m_grabs.erase(carried);
            }
            it = grab.held ? std::next(it) : m_grab_requests.erase(it);
        }
    }

    /* Forge: what is carried turns about the world's up and the view's
     * right, and grows or shrinks */
    void edit_carried(Proxy& p, Physics::Grab const& grab, auto& held, f32 seconds)
    {
        if(grab.turn != Vecf2{})
        {
            btMatrix3x3 const  to_camera = camera_transform(grab).getBasis().transpose();
            btQuaternion const yaw(to_camera * btVector3(0, 0, 1), -grab.turn.x * forge_turn_rate * seconds);
            btQuaternion const pitch(btVector3(1, 0, 0), grab.turn.y * forge_turn_rate * seconds);
            held.relative.setRotation(yaw * pitch * held.relative.getRotation());
        }
        if(grab.grow != 0.f)
            if(auto* model = p.template get<Model>(held.object))
                model->scale = std::clamp(
                    model->scale * std::exp(grab.grow * forge_grow_rate * seconds), forge_scale_min, forge_scale_max);
    }

    /* Collision follows a Model's scale; animated hulls are left as they are */
    void follow_scales(Proxy& p)
    {
        for(auto& [id, body] : m_bodies)
        {
            auto const* model = p.template get<Model>(id);
            if(!model || model->scale == body.scale || !body.world_shape || !body.child_bones.empty())
                continue;
            body.scale = model->scale;
            body.world_shape->setLocalScaling(btVector3(body.scale, body.scale, body.scale));
            if(body.world_body && body.world_body->isInWorld())
                m_world->updateSingleAabb(body.world_body.get());
        }
    }

    /* Outside the active section's bounds box altogether */
    bool outside_section(Vecf3 const& pos) const
    {
        auto [p1, p2] = m_world_item->mesh->world_bounds.points();
        return !glm::all(glm::greaterThanEqual(pos, glm::min(p1, p2))) ||
               !glm::all(glm::lessThanEqual(pos, glm::max(p1, p2)));
    }

    /* Whether an object is in the active section */
    bool in_active_section(Vecf3 const& pos) const
    {
        if(!m_world_item || !m_world_item->mesh)
            return true;
        auto [p1, p2]  = m_world_item->mesh->world_bounds.points();
        Vecf3 const lo = glm::min(p1, p2);
        Vecf3 const hi = glm::max(p1, p2);
        if(!glm::all(glm::greaterThanEqual(pos, lo)) ||
           !glm::all(glm::lessThanEqual(pos, hi)))
            return false;
        for(f32 up : {0.f, .1f, .5f})
            if(m_world_item->find_cluster_tree(pos + Vecf3{0.f, 0.f, up}))
                return true;
        return false;
    }

    /* A body pushed into solid structure (a wall, through the floor) can't
     * find its way out of the hollow mesh: back to where it was last in
     * the open, still */
    /* A hard landing sinks a walker's feet into the ground, where its
     * capsule catches on the terrain's edges and won't walk: lifted back
     * on top of the ground under it */
    /* A thin item falling fast can pass a floor within a step, its swept
     * sphere too small to catch it: put it back on the side it came from */
    void stop_tunnelled_items()
    {
        for(auto const& [rb, from] : m_item_from)
        {
            auto* body = const_cast<btRigidBody*>(rb);
            btTransform at = body->getWorldTransform();
            btVector3 const to = at.getOrigin();
            btVector3 lo, hi;
            body->getAabb(lo, hi);
            btVector3 const half = (hi - lo) * .5f;
            /* Moving less than half its size it can't pass through; contacts
             * keep it out, and a lift here would bounce it awake forever */
            if((to - from).length() < half[half.minAxis()])
                continue;
            btCollisionWorld::ClosestRayResultCallback floor(from, to);
            floor.m_collisionFilterMask = btBroadphaseProxy::StaticFilter;
            m_world->rayTest(from, to, floor);
            if(!floor.hasHit() || floor.m_hitNormalWorld.dot(to - from) >= 0.f)
                continue;
            btVector3 const n = floor.m_hitNormalWorld;
            f32 const lift = f32(std::abs(n.x()) * half.x() + std::abs(n.y()) * half.y() +
                                 std::abs(n.z()) * half.z());
            at.setOrigin(floor.m_hitPointWorld + n * (lift + .01f));
            body->setWorldTransform(at);
            if(auto* motion = body->getMotionState())
                motion->setWorldTransform(at);
            btVector3 v = body->getLinearVelocity();
            v -= n * std::min(f32(v.dot(n)), 0.f);
            body->setLinearVelocity(v);
        }
    }

    void lift_sunk_walkers()
    {
        for(auto& [id, body] : m_bodies)
        {
            if(!body.is_biped() || !body.world_body ||
               body.world_body->getInvMass() <= 0.f || !body.world_body->isActive() ||
               m_corpses.contains(id))
                continue;
            btVector3 lo, hi;
            body.world_body->getAabb(lo, hi);
            btTransform     at   = body.world_body->getWorldTransform();
            btVector3 const from = at.getOrigin();
            btVector3 const to   = from - btVector3(0, 0, from.z() - lo.z() + sunk_most);
            btCollisionWorld::ClosestRayResultCallback ground(from, to);
            ground.m_collisionFilterMask = btBroadphaseProxy::StaticFilter;
            m_world->rayTest(from, to, ground);
            if(!ground.hasHit())
                continue;
            f32 const sunk = f32(ground.m_hitPointWorld.z() - lo.z());
            if(sunk <= sunk_tolerance || sunk > sunk_most)
                continue;
            at.getOrigin() += btVector3(0, 0, sunk);
            body.world_body->setWorldTransform(at);
            if(auto* motion = body.world_body->getMotionState())
                motion->setWorldTransform(at);
            btVector3 v = body.world_body->getLinearVelocity();
            v.setZ(std::max(f32(v.z()), 0.f));
            body.world_body->setLinearVelocity(v);
        }
    }

    void unstick()
    {
        if(!m_world_item || !m_world_item->mesh)
            return;
        for(auto& [id, body] : m_bodies)
        {
            auto* rb = body.world_body.get();
            if(!rb || rb->getInvMass() <= 0.f || !rb->isActive())
                continue;
            /* Carried by a seat or a script, where it is says nothing of
             * where it may be put back to */
            if(m_scripted.contains(id) || m_seated.contains(id) ||
               (rb->getCollisionFlags() & btCollisionObject::CF_NO_CONTACT_RESPONSE))
            {
                body.has_open    = false;
                body.solid_steps = 0;
                continue;
            }
            btVector3 const at = rb->getCenterOfMassPosition();
            Vecf3 const     point{at.x(), at.y(), at.z()};
            /* Past open bounds (the RS2 world) no cluster is ever around:
             * the level's walls say nothing of it */
            if(m_open_bounds && outside_section(point))
            {
                body.has_open    = false;
                body.solid_steps = 0;
                continue;
            }
            if(m_world_item->find_cluster_tree(point) ||
               m_world_item->find_cluster_tree(point + Vecf3{0.f, 0.f, .1f}))
            {
                body.open_at     = rb->getWorldTransform();
                body.has_open    = true;
                body.solid_steps = 0;
                body.rescues     = 0;
                continue;
            }
            /* Clusterless right at a surface is the render tree's edge, not
             * solid: only through a collision surface since is */
            btVector3 const was = body.open_at.getOrigin() +
                                  (at - rb->getWorldTransform().getOrigin());
            Vecf3 const     from{was.x(), was.y(), was.z()};
            auto const      hit = body.has_open ? m_world_item->raycast(from, point) : std::nullopt;
            /* Deep behind the surface crossed, not resting on it */
            if(!hit || glm::dot(from + (point - from) * hit->t - point, hit->normal) < unstick_depth)
            {
                body.solid_steps = 0;
                continue;
            }
            /* Put back again and again, something else holds it there */
            if(++body.solid_steps < unstick_steps || body.rescues >= unstick_tries)
                continue;
            body.rescues++;
            rb->setWorldTransform(body.open_at);
            rb->setInterpolationWorldTransform(body.open_at);
            rb->setLinearVelocity(btVector3(0, 0, 0));
            rb->setAngularVelocity(btVector3(0, 0, 0));
            rb->setInterpolationLinearVelocity(btVector3(0, 0, 0));
            body.solid_steps = 0;
        }
    }

    /* Fallen through the level onto the floor of its bounds: no cluster
     * holds it, so no real floor is under it */
    bool out_of_world(Vecf3 const& pos) const
    {
        if(!m_world_item || !m_world_item->mesh || m_open_bounds)
            return false;
        auto [p1, p2] = m_world_item->mesh->world_bounds.points();
        if(pos.z > std::min(p1.z, p2.z) + out_of_world_depth)
            return false;
        for(f32 up : {0.f, .5f, 1.f})
            if(m_world_item->find_cluster_tree(pos + Vecf3{0.f, 0.f, up}))
                return false;
        return true;
    }

    /* This section's ground somewhere below; otherwise it lies on another
     * section's and would fall through this one */
    bool grounded(Vecf3 const& pos) const
    {
        btVector3 const from(pos.x, pos.y, pos.z + .5f);
        btVector3 const to(pos.x, pos.y, pos.z - ground_reach);
        btCollisionWorld::ClosestRayResultCallback ground(from, to);
        ground.m_collisionFilterMask = btBroadphaseProxy::StaticFilter;
        m_world->rayTest(from, to, ground);
        if(!ground.hasHit())
            return false;
        /* The bounds box is no ground */
        return std::none_of(
            m_bounds.begin(), m_bounds.end(), [&ground](auto const& bound) {
                return bound.second.get() == ground.m_collisionObject;
            });
    }

    /* How far up a vehicle goes to stand on the floor it was placed under
     * (Coldsnap's jets, below a thin deck), or out of the floor it stands
     * deep in (Extinction's Phantoms), which would throw it */
    f32 lift_onto_floor(MassPoints const& data, btTransform const& body) const
    {
        f32 low = std::numeric_limits<f32>::max(), high = std::numeric_limits<f32>::lowest();
        for(auto const& point : data.points)
        {
            low  = std::min(low, point.position.z - point.radius);
            high = std::max(high, point.position.z + point.radius);
        }
        btVector3 const reach(0, 0, std::max(high - low, 0.f));
        auto const      level = [this](btVector3 const& from, btVector3 const& to) -> std::optional<f32> {
            btCollisionWorld::ClosestRayResultCallback ray(from, to);
            ray.m_collisionFilterMask = btBroadphaseProxy::StaticFilter;
            /* A deck's underside is no floor */
            ray.m_flags |= btTriangleRaycastCallback::kF_KeepUnflippedNormal;
            m_world->rayTest(from, to, ray);
            return ray.hasHit() && ray.m_hitNormalWorld.z() > 0.f ? std::optional<f32>(ray.m_hitPointWorld.z())
                                                                  : std::nullopt;
        };
        /* By its middle: a tail fin may well reach through the floor */
        bool const above = level(body.getOrigin(), body.getOrigin() - reach).has_value();
        f32        lift  = 0.f;
        for(auto const& point : data.points)
        {
            Vecf3 const     rel  = point.position - data.center_of_mass;
            btVector3 const at   = body * btVector3(rel.x, rel.y, rel.z);
            btVector3 const foot = at - btVector3(0, 0, point.radius);
            btVector3 const top(at.x(), at.y(), above ? std::max(body.getOrigin().z(), at.z()) : at.z() + reach.z());
            if(auto const floor = level(top, above ? foot : at))
                lift = std::max(lift, *floor - foot.z());
        }
        return above && lift < data.ground_depth * .5f ? 0.f : lift;
    }

    static btTransform yaw_basis(f32 yaw)
    {
        btTransform transform;
        transform.setIdentity();
        transform.setRotation(btQuaternion(btVector3(0, 0, 1), yaw));
        return transform;
    }

    /* Something to stand on: an upward contact, else a ray just below.
     * `bipeds_count`: other bipeds count as ground */
    bool on_ground(btRigidBody const& body, bool bipeds_count) const
    {
        return ground_under(body, bipeds_count) != nullptr;
    }

    /* A body's own contacts, kept by body: going through the world's for
     * each of hundreds of bodies costs more than stepping them */
    contact_list_t const& contacts_of(btCollisionObject const& body) const
    {
        if(std::exchange(m_contacts_revision, m_dispatcher->revision) != m_dispatcher->revision)
        {
            for(auto& [_, list] : m_contacts)
                list.clear();
            for(int i = 0; i < m_dispatcher->getNumManifolds(); ++i)
            {
                btPersistentManifold const* manifold = m_dispatcher->getManifoldByIndexInternal(i);
                m_contacts[manifold->getBody0()].push_back(manifold);
                m_contacts[manifold->getBody1()].push_back(manifold);
            }
            std::erase_if(m_contacts, [](auto const& c) { return c.second.empty(); });
        }
        static contact_list_t const none;
        auto const                  it = m_contacts.find(&body);
        return it != m_contacts.end() ? it->second : none;
    }

    /* What a body stands on */
    btCollisionObject const* ground_under(
        btRigidBody const& body, bool bipeds_count) const
    {
        using filter = btBroadphaseProxy::CollisionFilterGroups;
        auto counts  = [bipeds_count](btCollisionObject const* other) {
            return other->hasContactResponse() &&
                   (bipeds_count ||
                    !(other->getBroadphaseHandle()->m_collisionFilterGroup &
                      filter::CharacterFilter));
        };

        for(btPersistentManifold const* manifold : contacts_of(body))
        {
            btCollisionObject const* a = manifold->getBody0();
            btCollisionObject const* b = manifold->getBody1();
            if(!counts(a == &body ? b : a))
                continue;
            for(int j = 0; j < manifold->getNumContacts(); j++)
            {
                auto const& point = manifold->getContactPoint(j);
                if(point.getDistance() > ground_contact_slop)
                    continue;
                /* Points from b to a: the push on this body */
                f32 const up = (a == &body ? 1.f : -1.f) *
                               static_cast<f32>(point.m_normalWorldOnB.z());
                if(up > ground_normal_min)
                    return a == &body ? b : a;
            }
        }

        struct probe_t : btCollisionWorld::ClosestRayResultCallback
        {
            btCollisionObject const* self;

            probe_t(
                btVector3 const&         from,
                btVector3 const&         to,
                btCollisionObject const* self)
                : ClosestRayResultCallback(from, to)
                , self(self)
            {
            }

            bool needsCollision(btBroadphaseProxy* proxy) const override
            {
                auto const* object =
                    static_cast<btCollisionObject const*>(proxy->m_clientObject);
                return object != self && object->hasContactResponse() &&
                       ClosestRayResultCallback::needsCollision(proxy);
            }
        };
        btVector3 lo, hi;
        body.getAabb(lo, hi);
        btVector3 const centre = (lo + hi) * .5f;
        btVector3 const from(centre.x(), centre.y(), lo.z() + ground_probe_up);
        btVector3 const to(centre.x(), centre.y(), lo.z() - ground_probe_down);
        probe_t         hit(from, to, &body);
        if(!bipeds_count)
            hit.m_collisionFilterMask ^= filter::CharacterFilter;
        m_world->rayTest(from, to, hit);
        return hit.hasHit() ? hit.m_collisionObject : nullptr;
    }

    /* A moving body something stands on; bipeds aren't stood on */
    btRigidBody const* deck_under(btRigidBody const& body) const
    {
        using filter     = btBroadphaseProxy::CollisionFilterGroups;
        auto const* ground = ground_under(body, false);
        auto const* deck   = ground ? btRigidBody::upcast(ground) : nullptr;
        if(!deck || !deck->getUserPointer() ||
           (deck->isStaticObject() && !deck->isKinematicObject()) ||
           deck->getActivationState() == ISLAND_SLEEPING ||
           (deck->getBroadphaseHandle()->m_collisionFilterGroup &
            filter::CharacterFilter) ||
           /* Let out inside it, it falls through rather than rides */
           !body.checkCollideWith(deck))
            return nullptr;
        return deck;
    }

    /* Vehicle hulls take the grip of what rides on them, but leave the
     * ground to the mass points */
    static bool deck_contact(
        btManifoldPoint&                cp,
        btCollisionObjectWrapper const* a,
        int,
        int,
        btCollisionObjectWrapper const* b,
        int,
        int)
    {
        auto const* first = a->getCollisionObject();
        auto const* other =
            first->getCollisionFlags() &
                    btCollisionObject::CF_CUSTOM_MATERIAL_CALLBACK
                ? b->getCollisionObject()
                : first;
        if(other->isStaticObject() && !other->isKinematicObject())
            return false;
        cp.m_combinedFriction = other->getFriction();
        return true;
    }

    /* Kinematic followers move over the frame's steps, so whatever touches
     * them sees how fast they go */
    void glide(f32 t)
    {
        for(auto const& [id, g] : m_glides)
        {
            auto it = m_bodies.find(id);
            if(it == m_bodies.end())
                continue;
            btTransform at;
            at.setOrigin(g.from.getOrigin().lerp(g.to.getOrigin(), t));
            at.setRotation(g.from.getRotation().slerp(g.to.getRotation(), t));
            it->second.world_body->setWorldTransform(at);
        }
    }

    /* Vehicles running into units, once a frame. Speeds come from how far
     * each body moved, and contacts are tested pair by pair, so a vehicle
     * and a unit that are both kinematic here (driven and walked on other
     * peers) still meet */
    void report_struck(f32 seconds)
    {
        if(!m_bus || seconds <= 0.f)
            return;
        std::map<u64, btVector3> moved;
        for(auto const& [id, body] : m_bodies)
            if(body.world_body)
            {
                btVector3 const at = body.world_body->getCenterOfMassPosition();
                if(auto last = m_last_at.find(id); last != m_last_at.end())
                    moved[id] = (at - last->second) / seconds;
                m_last_at[id] = at;
            }
        std::erase_if(m_last_at, [this](auto const& at) {
            return !m_bodies.contains(at.first);
        });

        using Shape = Physics::BodyCreationShape;
        struct touch_t : btCollisionWorld::ContactResultCallback
        {
            btVector3 point{};
            bool      hit{false};

            btScalar addSingleResult(
                btManifoldPoint& cp,
                btCollisionObjectWrapper const*,
                int,
                int,
                btCollisionObjectWrapper const*,
                int,
                int) override
            {
                if(cp.getDistance() <= ground_contact_slop)
                {
                    point = cp.getPositionWorldOnA();
                    hit   = true;
                }
                return 0;
            }
        };
        for(auto const& [vehicle_id, vehicle] : m_bodies)
        {
            auto const velocity = moved.find(vehicle_id);
            if(!vehicle.mass_points || velocity == moved.end() ||
               velocity->second.length() < struck_speed || m_recorded.contains(vehicle_id))
                continue;
            for(auto const& [unit_id, unit] : m_bodies)
            {
                btRigidBody* const body = unit.world_body.get();
                if(unit.group != Shape::Character || !body ||
                   (body->getCollisionFlags() &
                    btCollisionObject::CF_NO_CONTACT_RESPONSE))
                    continue;
                /* Riding on top of it is not being run down, nor is being
                 * carried by a script, as riders in its seats are */
                if(unit.deck == vehicle_id || deck_under(*body) == vehicle.world_body.get() ||
                   m_scripted.contains(unit_id))
                    continue;
                btVector3 toward = body->getCenterOfMassPosition() -
                                   vehicle.world_body->getCenterOfMassPosition();
                toward.setZ(0.f);
                if(toward.length2() < 1e-6f)
                    continue;
                toward.normalize();
                btVector3 relative = velocity->second;
                if(auto own = moved.find(unit_id); own != moved.end())
                    relative -= own->second;
                f32 const speed = relative.dot(toward);
                if(speed < struck_speed)
                    continue;
                auto const pair = std::pair{vehicle_id, unit_id};
                if(auto last = m_last_struck.find(pair);
                   last != m_last_struck.end() &&
                   m_steps - last->second < struck_cooldown)
                    continue;
                touch_t touch;
                m_world->contactPairTest(vehicle.world_body.get(), body, touch);
                if(!touch.hit)
                    continue;
                m_last_struck[pair] = m_steps;
                Physics::Event      event{Physics::Event::UnitStruck};
                Physics::UnitStruck struck{
                    .vehicle = vehicle_id,
                    .unit    = unit_id,
                    .point   = {touch.point.x(), touch.point.y(), touch.point.z()},
                    .speed   = speed,
                };
                m_bus->process(event, &struck);
            }
        }
    }

    /* Moves a rider's body onto its seated model */
    void seat_body(
        u64 entity_id, Model const& model, PlayerInfo::biped_shape_t const& shape)
    {
        auto it = m_bodies.find(entity_id);
        if(it == m_bodies.end())
            return;
        Vecf3 const origin =
            model.position + model.rotation * Vecf3{0, 0, shape.height / 2};
        btTransform transform;
        transform.setRotation(btQuaternion(
            model.rotation.x, model.rotation.y, model.rotation.z, model.rotation.w));
        transform.setOrigin(btVector3(origin.x, origin.y, origin.z));
        it->second.world_body->setWorldTransform(transform);
    }

    /* Turns a posed hull body that cannot rotate itself, in place */
    void face(u64 entity_id, f32 yaw)
    {
        auto it = m_bodies.find(entity_id);
        if(it == m_bodies.end() || it->second.child_bones.empty())
            return;
        btTransform& transform = it->second.world_body->getWorldTransform();
        transform.setRotation(btQuaternion(btVector3(0, 0, 1), yaw));
    }

    /* A remote player's body is where its owner was a round trip ago: put
     * there, it would shove what has since moved into that spot. It holds
     * back instead, and one already inside something (spawned on another
     * player) passes through until it is clear */
    void move_kinematic(
        u64 entity_id, Vecf3 const& position, std::optional<f32> yaw = {}, bool lagged = false)
    {
        auto it = m_bodies.find(entity_id);
        if(it == m_bodies.end())
            return;
        btRigidBody& body      = *it->second.world_body;
        btTransform  transform = yaw ? yaw_basis(*yaw) : m_world_basis;
        transform.setOrigin(btVector3(position.x, position.y, position.z));
        if(lagged && m_passing.contains(entity_id))
        {
            /* Solid again only once clear of everything */
            if(!sinks_into_bodies(body, transform, false))
            {
                m_passing.erase(entity_id);
                body.setCollisionFlags(
                    body.getCollisionFlags() & ~btCollisionObject::CF_NO_CONTACT_RESPONSE);
            }
        } else if(lagged && sinks_into_bodies(body, transform, true))
        {
            if(sinks_into_bodies(body, body.getWorldTransform(), false))
            {
                m_passing.insert(entity_id);
                body.setCollisionFlags(
                    body.getCollisionFlags() | btCollisionObject::CF_NO_CONTACT_RESPONSE);
            } else
                transform.setOrigin(body.getWorldTransform().getOrigin());
        }
        body.setWorldTransform(transform);
    }

    /* Placed at `at`, it would sink into a body that moves; `standing`
     * lets it rest lightly on one, as on a deck */
    bool sinks_into_bodies(btRigidBody& body, btTransform const& at, bool standing)
    {
        struct sink_t : btCollisionWorld::ContactResultCallback
        {
            bool standing{false};
            bool hit{false};

            /* Passed over before their hulls are met: in a crowd of remote
             * players, all the others */
            bool needsCollision(btBroadphaseProxy* proxy) const override
            {
                auto const* other = static_cast<btCollisionObject const*>(proxy->m_clientObject);
                return !hit && !other->isStaticOrKinematicObject() &&
                       !(other->getCollisionFlags() & btCollisionObject::CF_NO_CONTACT_RESPONSE) &&
                       ContactResultCallback::needsCollision(proxy);
            }

            btScalar addSingleResult(
                btManifoldPoint&                cp,
                btCollisionObjectWrapper const*,
                int,
                int,
                btCollisionObjectWrapper const*,
                int,
                int) override
            {
                f32 const depth = -cp.getDistance();
                bool const rests = standing &&
                                   std::abs(cp.m_normalWorldOnB.z()) >= standing_normal &&
                                   depth < resting_overlap;
                if(depth > lagged_overlap && !rests)
                    hit = true;
                return 0;
            }
        };
        btTransform const was = body.getWorldTransform();
        body.setWorldTransform(at);
        sink_t sink;
        sink.standing                = standing;
        sink.m_collisionFilterGroup  = body.getBroadphaseHandle()->m_collisionFilterGroup;
        sink.m_collisionFilterMask   = body.getBroadphaseHandle()->m_collisionFilterMask;
        m_world->contactTest(&body, sink);
        body.setWorldTransform(was);
        return sink.hit;
    }

    /* Wire box following the probe sphere, drawn through the existing
     * debug line pass (RenderingParameters::debug_markers gates it).
     * Vertex slot is reserved once (acquire_strip), the 16 line-strip
     * points are rewritten every frame. */
    template<class P>
    void update_probe_marker(P& p)
    {
        DebugMarkers* markers;
        p.subsystem(markers);
        if(!markers->available())
            return;
        m_markers = markers;

        if(!m_marker_spawned)
        {
            m_probe_slot = markers->acquire_strip(16);
            if(!m_probe_slot.valid())
                return;
            compo::EntityRecipe marker;
            marker.components = {compo::type_hash_v<DebugDraw>()};
            auto       ent    = p.create_entity(marker);
            DebugDraw& draw   = ent.template get<DebugDraw>();
            draw.data.arrays  = {
                 .count  = m_probe_slot.vert_count,
                 .offset = m_probe_slot.vert_offset,
            };
            draw.color_ptr   = m_probe_slot.color_idx;
            m_marker_spawned = true;
        }

        auto const& org = m_probe_body->getWorldTransform().getOrigin();
        Vecf3       lo  = Vecf3{org.x(), org.y(), org.z()} - probe_radius;
        Vecf3       hi  = Vecf3{org.x(), org.y(), org.z()} + probe_radius;

        auto const box = DebugMarkers::box_vertices(lo, hi);
        markers->map();
        markers->put_strip(
            m_probe_slot.vert_offset,
            m_probe_slot.color_idx,
            box,
            Vecf3{1.f, .5f, 0.f});
        markers->unmap();
    }

    BSPItem const* find_section_item(BSPCache<V> const& cache) const
    {
        for(auto& [id, candidate] : cache.m_cache)
            if(candidate.valid() &&
               candidate.section_idx == cache.active_section &&
               !candidate.coll_surfaces.empty())
                return &candidate;
        return nullptr;
    }

    /* Planes on the section's world bounds, facing in: objects flung out of
     * the level stop at its box instead of falling forever. Open bounds are
     * slabs instead, which leave far-off places (the RS2 world) alone */
    void build_bounds(BSPItem const& item)
    {
        clear_bounds();
        auto [p1, p2]  = item.mesh->world_bounds.points();
        Vecf3 const lo = glm::min(p1, p2);
        Vecf3 const hi = glm::max(p1, p2);
        Vecf3 const centre = (lo + hi) * .5f;
        Vecf3 const half   = (hi - lo) * .5f + bounds_depth;
        for(u32 axis = 0; axis < 3; axis++)
            for(f32 sign : {1.f, -1.f})
            {
                f32 const face = sign > 0.f ? lo[axis] : hi[axis];
                btTransform at;
                at.setIdentity();
                /* A slab just outside the face, not a plane: a plane's box is
                 * the whole world, so every hull of every body kept a contact
                 * pair with each of the six */
                Vecf3 extent = half, origin = centre;
                extent[axis] = bounds_depth * .5f;
                origin[axis] = face - sign * bounds_depth * .5f;
                auto shape   = std::unique_ptr<btCollisionShape>(
                    std::make_unique<btBoxShape>(btVector3(extent.x, extent.y, extent.z)));
                at.setOrigin(btVector3(origin.x, origin.y, origin.z));
                btRigidBody::btRigidBodyConstructionInfo info(0.f, nullptr, shape.get());
                info.m_startWorldTransform = at;
                auto body = std::make_unique<btRigidBody>(info);
                body->setFriction(1.f);
                m_world->addRigidBody(body.get());
                m_bounds.push_back({std::move(shape), std::move(body)});
                m_ray_sets_stale = true;
            }
    }

    void open_bounds()
    {
        m_open_bounds = true;
        if(m_world_item && m_world_item->mesh && !m_bounds.empty())
            build_bounds(*m_world_item);
    }

    void clear_bounds()
    {
        for(auto& [shape, body] : m_bounds)
            m_world->removeRigidBody(body.get());
        m_bounds.clear();
        m_ray_sets_stale = true;
    }

    void rebuild_world(BSPCache<V> const& cache)
    {
        Coffee::ProfContext _("Physics::rebuild_world()");
        m_built_section = cache.active_section;

        BSPItem const* item = find_section_item(cache);
        m_world_item        = item;

        /* Tear down previous static body */
        if(m_world_body)
        {
            m_world->removeRigidBody(m_world_body.get());
            m_world_body.reset();
            clear_bounds();
        }
        if(m_probe_body)
        {
            m_world->removeRigidBody(m_probe_body.get());
            m_probe_body.reset();
        }
        m_world_shape.reset();
        m_mesh_iface.reset();
        m_triangles.clear();
        m_tri_surface.clear();

        if(!item)
        {
            Coffee::Profiler::Profile(
                "Physics::rebuild_world() no collision mesh");
            cDebug(
                "physics: no collision mesh for section {}", m_built_section);
            return;
        }

        auto t0 = steady_clock::now();
        triangulate(*item);
        auto t1 = steady_clock::now();

        btIndexedMesh mesh;
        mesh.m_numTriangles = static_cast<int>(m_triangles.size() / 3);
        mesh.m_triangleIndexBase =
            reinterpret_cast<unsigned char const*>(m_triangles.data());
        mesh.m_triangleIndexStride = 3 * sizeof(i32);
        mesh.m_numVertices = static_cast<int>(item->coll_vertices.size());
        /* Zero-copy: vertex positions read in place from the mapped tag
         * data; collision::vertex is {Vecf3 point; i32 first_edge} = 16 B */
        mesh.m_vertexBase =
            reinterpret_cast<unsigned char const*>(item->coll_vertices.data());
        mesh.m_vertexStride = sizeof(blam::collision::vertex);
        mesh.m_vertexType   = PHY_FLOAT;

        m_mesh_iface = std::make_unique<btTriangleIndexVertexArray>();
        m_mesh_iface->addIndexedMesh(mesh, PHY_INTEGER);

        auto t2       = steady_clock::now();
        m_world_shape = std::make_unique<btBvhTriangleMeshShape>(
            m_mesh_iface.get(), true /* compress BVH */);
        auto t3 = steady_clock::now();

        btRigidBody::btRigidBodyConstructionInfo info(
            0.f, nullptr, m_world_shape.get());
        info.m_startWorldTransform.setIdentity();
        m_world_body = std::make_unique<btRigidBody>(info);
        m_world_body->setFriction(1.f);
        m_world->addRigidBody(m_world_body.get());
        build_bounds(*item);

        cDebug(
            "physics: section {} baked: {} surfaces -> {} tris, "
            "{} verts (zero-copy); triangulate {} us, BVH build {} us",
            m_built_section,
            item->coll_surfaces.size(),
            m_triangles.size() / 3,
            item->coll_vertices.size(),
            duration_cast<microseconds>(t1 - t0).count(),
            duration_cast<microseconds>(t3 - t2).count());

        validate_raycasts(*item);
        m_frame = 0;
    }

    template<typename IType, Physics::Event::type_t Type>
    auto create_body(Physics::BodyCreation<IType, Type> const& body_create)
    {
        cDebug("create_body({})", body_create.entity_id);
        entity_body& entity_body = m_bodies[body_create.entity_id];
        /* A new body stands; the old one's address may come back for it */
        m_corpses.erase(body_create.entity_id);

        if(entity_body.world_body)
        {
            forget_apart(entity_body);
            m_world->removeRigidBody(entity_body.world_body.get());
            entity_body.world_body.reset();
            entity_body.world_shape.reset();
            entity_body.mesh_iface.reset();
        }

        btIndexedMesh mesh;
        mesh.m_numTriangles        = body_create.indices.size() / 3;
        mesh.m_triangleIndexStride = sizeof(IType) * 3;
        mesh.m_indexType           = []() {
            if constexpr(std::is_same_v<IType, u16>)
                return PHY_SHORT;
            if constexpr(std::is_same_v<IType, u32>)
                return PHY_INTEGER;
        }();
        mesh.m_numVertices =
            body_create.vertices.size_bytes() / body_create.vertex_stride;
        mesh.m_vertexStride = body_create.vertex_stride;
        mesh.m_vertexType   = [&body_create]() {
            switch(body_create.vertex_type)
            {
            default:
                return PHY_FLOAT;
            }
        }();

        mesh.m_vertexBase =
            reinterpret_cast<unsigned char const*>(body_create.vertices.data());
        mesh.m_triangleIndexBase =
            reinterpret_cast<unsigned char const*>(body_create.indices.data());

        entity_body.mesh_iface = std::make_unique<btTriangleIndexVertexArray>();
        entity_body.mesh_iface->addIndexedMesh(mesh, mesh.m_indexType);
        entity_body.world_shape = std::make_unique<btBvhTriangleMeshShape>(
            entity_body.mesh_iface.get(), true);
        btRigidBody::btRigidBodyConstructionInfo info{
            body_create.mass,
            nullptr,
            entity_body.world_shape.get(),
        };
        entity_body.world_body = std::make_unique<btRigidBody>(info);
        m_ray_sets_stale = true;
        entity_body.world_body->setFriction(1.f);
        entity_body.world_body->setUserPointer(
            reinterpret_cast<void*>(
                static_cast<uintptr_t>(body_create.entity_id)));
        m_world->addRigidBody(entity_body.world_body.get());
    }

    /* Create body with pre-defined shape
     */
    auto create_body(Physics::BodyCreationShape const& body_create)
    {
        entity_body& entity_body = m_bodies[body_create.entity_id];
        /* Placed anew, out of a seat or teleported: where the old one was
         * last in the open says nothing of where this one stands */
        entity_body.has_open    = false;
        entity_body.solid_steps = 0;
        entity_body.rescues     = 0;

        /* Same teardown as the mesh path above: the previous body must
         * leave the world before its unique_ptr is overwritten, otherwise
         * the broadphase keeps a dangling pointer and the next
         * stepSimulation() crashes. */
        m_corpses.erase(body_create.entity_id);
        if(entity_body.world_body)
        {
            forget_apart(entity_body);
            detach(entity_body);
            entity_body.world_body.reset();
            entity_body.world_shape.reset();
            entity_body.child_shapes.clear();
            entity_body.child_meshes.clear();
            entity_body.mesh_iface.reset();
            entity_body.surfaces.reset();
        }
        entity_body.child_bones.clear();
        entity_body.child_bounds.clear();
        entity_body.child_heads.clear();
        entity_body.created = m_steps;
        entity_body.slope_up =
            body_create.max_slope > 0.f ? std::cos(body_create.max_slope) : 0.f;

        switch(body_create.shape)
        {
        case Physics::BodyCreationShape::Capsule: {
            auto capsule = std::make_unique<btCapsuleShape>(
                body_create.scale.x, body_create.scale.z);
            entity_body.world_shape = std::move(capsule);
            break;
        }
        case Physics::BodyCreationShape::Sphere: {
            entity_body.world_shape =
                std::make_unique<btSphereShape>(body_create.scale.x);
            break;
        }
        case Physics::BodyCreationShape::Box: {
            entity_body.world_shape = std::make_unique<btBoxShape>(btVector3(
                body_create.scale.x, body_create.scale.y, body_create.scale.z));
            break;
        }
        case Physics::BodyCreationShape::Hulls: {
            if(!body_create.hulls)
                break;
            auto compound = std::make_unique<hulls_t>();
            if(f32 const r = body_create.pill.x; r > 0.f && body_create.pill.y > 0.f && body_create.posed)
            {
                f32 const middle = body_create.offset.z + body_create.pill.y * .5f;
                f32 const half   = std::max(body_create.pill.y * .5f - r, 0.f);
                compound->radius = r;
                compound->low    = btVector3(body_create.offset.x, body_create.offset.y, middle - half);
                compound->high   = btVector3(body_create.offset.x, body_create.offset.y, middle + half);
                compound->pill   = std::make_unique<btCapsuleShapeZ>(r, half * 2.f);
            }
            for(auto const& node : body_create.hulls->nodes)
            {
                /* What doesn't move under its own power keeps a hollow
                 * node hollow, as a mesh */
                if(!node.concave.empty() && !Physics::BodyCreationShape::is_biped(body_create.group) &&
                   (body_create.kinematic || body_create.mass <= 0.f))
                {
                    auto mesh = std::make_unique<btTriangleMesh>();
                    for(size_t i = 0; i + 2 < node.concave.size(); i += 3)
                    {
                        auto pt = [&](Vecf3 const& v) {
                            Vecf3 const at = v + body_create.offset;
                            return btVector3(at.x, at.y, at.z);
                        };
                        mesh->addTriangle(pt(node.concave[i]), pt(node.concave[i + 1]), pt(node.concave[i + 2]));
                    }
                    auto shape = std::make_unique<btBvhTriangleMeshShape>(mesh.get(), true);
                    btTransform identity;
                    identity.setIdentity();
                    compound->addChildShape(identity, shape.get());
                    entity_body.child_shapes.push_back(std::move(shape));
                    entity_body.child_meshes.push_back(std::move(mesh));
                    if(body_create.posed)
                    {
                        Vecf3 lo(std::numeric_limits<f32>::max());
                        Vecf3 hi(std::numeric_limits<f32>::lowest());
                        for(auto const& pt : node.points)
                        {
                            lo = glm::min(lo, pt + body_create.offset);
                            hi = glm::max(hi, pt + body_create.offset);
                        }
                        entity_body.child_bones.push_back(node.bone);
                        entity_body.child_bounds.push_back({lo, hi});
                        entity_body.child_heads.push_back(node.head);
                    }
                    continue;
                }
                /* Moving and hollow: a thin slab per surface, so a bay or
                 * cockpit stays open where one hull would fill it in */
                if(!node.polygons.empty() && !body_create.posed && !Physics::BodyCreationShape::is_biped(body_create.group))
                {
                    btTransform identity;
                    identity.setIdentity();
                    auto slabs = slabs_of(node, body_create.offset);
                    for(auto const& slab : *slabs)
                        compound->addChildShape(identity, slab.get());
                    entity_body.shared_shapes.push_back(std::move(slabs));
                    if(!entity_body.surfaces)
                        entity_body.surfaces = surfaces_of(*body_create.hulls, body_create.offset);
                    continue;
                }
                auto hull = std::make_unique<btConvexHullShape>();
                for(auto const& pt : node.points)
                {
                    Vecf3 const at = pt + body_create.offset;
                    hull->addPoint(btVector3(at.x, at.y, at.z), false);
                }
                /* Bullet's default 0.04 margin would grow every node */
                hull->setMargin(hull_margin);
                hull->recalcLocalAabb();
                if(!Physics::BodyCreationShape::is_biped(body_create.group))
                    hull->setUserIndex(static_cast<int>(piece_t::whole));
                btTransform identity;
                identity.setIdentity();
                compound->addChildShape(identity, hull.get());
                entity_body.child_shapes.push_back(std::move(hull));
                if(body_create.posed)
                {
                    Vecf3 lo(std::numeric_limits<f32>::max());
                    Vecf3 hi(std::numeric_limits<f32>::lowest());
                    for(auto const& pt : node.points)
                    {
                        lo = glm::min(lo, pt + body_create.offset);
                        hi = glm::max(hi, pt + body_create.offset);
                    }
                    entity_body.child_bones.push_back(node.bone);
                    entity_body.child_bounds.push_back({lo, hi});
                    entity_body.child_heads.push_back(node.head);
                }
            }
            /* An upright biped stands on its feet, as on Halo's pill, even
             * where its collision model stops short of them (Cortana) */
            if(body_create.posed && body_create.lock.rotation)
            {
                entity_body.foot = std::make_unique<btSphereShape>(foot_radius);
                btTransform at;
                at.setIdentity();
                at.setOrigin(btVector3(
                    body_create.offset.x, body_create.offset.y, body_create.offset.z + foot_radius));
                compound->addChildShape(at, entity_body.foot.get());
            }
            entity_body.world_shape = std::move(compound);
            entity_body.child_offset = body_create.offset;
            break;
        }
        case Physics::BodyCreationShape::Mesh: {
            if(!body_create.hulls || body_create.hulls->triangles.empty())
                break;
            auto        mesh = std::make_unique<btTriangleMesh>();
            auto const& tris = body_create.hulls->triangles;
            for(size_t i = 0; i + 2 < tris.size(); i += 3)
            {
                auto pt = [&](Vecf3 const& v) {
                    Vecf3 const at = v + body_create.offset;
                    return btVector3(at.x, at.y, at.z);
                };
                mesh->addTriangle(pt(tris[i]), pt(tris[i + 1]), pt(tris[i + 2]));
            }
            entity_body.world_shape =
                std::make_unique<btBvhTriangleMeshShape>(mesh.get(), true);
            entity_body.mesh_iface         = std::move(mesh);
            entity_body.triangle_materials = body_create.hulls->triangle_materials;
            break;
        }
        }
        /* Primitives are centred on the body; move them off it */
        bool const primitive =
            body_create.shape == Physics::BodyCreationShape::Box ||
            body_create.shape == Physics::BodyCreationShape::Sphere;
        if(primitive && entity_body.world_shape &&
           body_create.offset != Vecf3{})
        {
            auto        compound = std::make_unique<btCompoundShape>();
            btTransform child;
            child.setIdentity();
            child.setOrigin(btVector3(
                body_create.offset.x,
                body_create.offset.y,
                body_create.offset.z));
            compound->addChildShape(child, entity_body.world_shape.get());
            entity_body.child_shapes.push_back(
                std::move(entity_body.world_shape));
            entity_body.world_shape = std::move(compound);
        }
        if(!entity_body.world_shape)
        {
            cWarning(
                "BodyCreationShape: unhandled shape {}, refusing to create "
                "a body with a null collision shape",
                magic_enum::enum_name(body_create.shape));
            return;
        }
        btVector3 local_inertia(0, 0, 0);
        if(body_create.mass > 0.f && body_create.mass_points)
        {
            auto const& moments = body_create.mass_points->moments;
            local_inertia       = btVector3(moments.x, moments.y, moments.z);
        } else if(body_create.mass > 0.f)
            entity_body.world_shape->calculateLocalInertia(
                body_create.mass, local_inertia);

        btRigidBody::btRigidBodyConstructionInfo info{
            body_create.mass,
            nullptr,
            entity_body.world_shape.get(),
            local_inertia,
        };
        entity_body.world_body = std::make_unique<btRigidBody>(info);
        m_ray_sets_stale = true;
        if(body_create.lock.rotation)
        {
            /* Upright biped: friction against the triangle soup makes the
             * capsule catch on surface seams and slopes when driven
             * horizontally. Its velocity is authored per-frame anyway, so
             * drop friction entirely — stopping is done by writing zero
             * horizontal velocity, not by friction. */
            entity_body.world_body->setFriction(0.f);
            entity_body.world_body->setAngularFactor(btVector3(0, 0, 0));
        } else
        {
            /* A vehicle's mass points do its friction; its hulls only
             * stop hard landings */
            entity_body.world_body->setFriction(
                body_create.mass_points ? 0.f : 1.f);
            if(body_create.mass_points)
                entity_body.world_body->setCollisionFlags(
                    entity_body.world_body->getCollisionFlags() |
                    btCollisionObject::CF_CUSTOM_MATERIAL_CALLBACK);
        }
        btTransform transform = m_world_basis;
        if(body_create.rotation)
            transform.setRotation(btQuaternion(
                body_create.rotation->x,
                body_create.rotation->y,
                body_create.rotation->z,
                body_create.rotation->w));
        else if(body_create.shape == Physics::BodyCreationShape::Hulls)
            transform = yaw_basis(body_create.yaw);
        transform.setOrigin(btVector3(
            body_create.position.x,
            body_create.position.y,
            body_create.position.z));
        entity_body.world_body->setWorldTransform(transform);
        entity_body.world_body->setUserPointer(
            reinterpret_cast<void*>(
                static_cast<uintptr_t>(body_create.entity_id)));
        if(body_create.sensor)
            entity_body.world_body->setCollisionFlags(
                entity_body.world_body->getCollisionFlags() |
                btCollisionObject::CF_NO_CONTACT_RESPONSE);
        if(body_create.kinematic)
        {
            entity_body.world_body->setCollisionFlags(
                entity_body.world_body->getCollisionFlags() |
                btCollisionObject::CF_KINEMATIC_OBJECT);
            entity_body.world_body->setActivationState(DISABLE_DEACTIVATION);
        }
        if(body_create.group == Physics::BodyCreationShape::Item)
        {
            /* Small and fast: sweep them so they can't tunnel the ground */
            btVector3 lo, hi;
            entity_body.world_shape->getAabb(transform, lo, hi);
            /* Items are placed by where they rest; started inside the floor
             * they would be pushed out through its back */
            if(f32 const sink = body_create.position.z - lo.z(); sink > 0.f)
            {
                transform.getOrigin().setZ(transform.getOrigin().z() + sink + .01f);
                entity_body.world_body->setWorldTransform(transform);
            }
            if(body_create.shape == Physics::BodyCreationShape::Sphere)
            {
                entity_body.world_body->setRollingFriction(.02f);
                entity_body.world_body->setSpinningFriction(.02f);
            }
        }
        if(body_create.mass > 0.f && !body_create.kinematic)
        {
            /* Swept by their thinnest side, or fast ones tunnel the BSP */
            btVector3 lo, hi;
            entity_body.world_shape->getAabb(transform, lo, hi);
            /* Vehicles are placed by their model origin on the ground, and
             * a hull reaching below it would sink out through the floor */
            if(auto const& points = body_create.mass_points)
            {
                btVector3 const com = transform.getBasis() *
                                      btVector3(
                                          points->center_of_mass.x,
                                          points->center_of_mass.y,
                                          points->center_of_mass.z);
                f32 const origin = transform.getOrigin().z() - com.z();
                if(f32 const sink = origin - lo.z(); sink > 0.f)
                {
                    transform.getOrigin().setZ(
                        transform.getOrigin().z() + sink + .01f);
                    entity_body.world_body->setWorldTransform(transform);
                    lo.setZ(lo.z() + sink + .01f);
                    hi.setZ(hi.z() + sink + .01f);
                }
            }
            if(f32 const lift = body_create.set_down && body_create.mass_points
                                    ? lift_onto_floor(*body_create.mass_points, transform)
                                    : 0.f;
               lift > 0.f)
            {
                transform.getOrigin().setZ(transform.getOrigin().z() + lift);
                entity_body.world_body->setWorldTransform(transform);
                lo.setZ(lo.z() + lift);
                hi.setZ(hi.z() + lift);
            }
            btVector3 const extent = hi - lo;
            f32 const       thin =
                std::min({extent.x(), extent.y(), extent.z()}) * .5f;
            entity_body.world_body->setCcdMotionThreshold(thin);
            entity_body.world_body->setCcdSweptSphereRadius(thin * .8f);
        }
        entity_body.group       = body_create.group;
        entity_body.mass_points = body_create.mass_points;
        add_to_world(*entity_body.world_body, body_create.group);
        if(body_create.tip_up > 0.f && !body_create.kinematic &&
           body_create.mass > 0.f)
        {
            /* Awake at rest too, or it stays wherever it fell */
            entity_body.world_body->setActivationState(DISABLE_DEACTIVATION);
            entity_body.tip_up = std::make_unique<TipUpAction>(
                *entity_body.world_body, body_create.tip_up);
            m_world->addAction(entity_body.tip_up.get());
        }
        if(auto const& points = body_create.mass_points;
           points && !body_create.kinematic && body_create.mass > 0.f)
        {
            btRigidBody& rigid = *entity_body.world_body;
            rigid.setGravity(m_world->getGravity() * points->gravity_scale);
            f32 const air = 1.f - std::pow(
                1.f - std::clamp(points->air_friction, 0.f, 1.f), 30.f);
            rigid.setDamping(air, air);
            entity_body.action = std::make_unique<MassPointAction>(
                rigid, points, body_create.drive);
            entity_body.action->ground_scale([this](btCollisionObject const* ground, int triangle) {
                return ground && ground == m_world_body.get() ? ground_friction(triangle) : 1.f;
            });
            m_world->addAction(entity_body.action.get());
            /* The coll hull sits just above the springs' rest (its tires are
             * smaller than the mass points'), so it meets the ground on every
             * bump: a soft, damped stop there instead of a rigid kick */
            if(points->ground_depth > 0.f && points->mass > 0.f)
            {
                f32 const gravity = rigid.getGravity().length();
                f32 const springs = points->mass * gravity /
                                    (MassPointAction::rest_depth_fraction *
                                     points->ground_depth);
                f32 const stiffness = hull_contact_stiffness * springs;
                rigid.setContactStiffnessAndDamping(
                    stiffness, 2.f * std::sqrt(stiffness * points->mass));
            }
        }
    }

    struct corpse_t
    {
        btRigidBody const* body{nullptr};
        f32                mass{0.f}; /*!< To be thrown with, while frozen */
        bool               frozen{false};
        btVector3          anchor{0, 0, 0}; /*!< Where it has stayed near */
        u32                still{0};        /*!< Frames it has stayed there */
        u32                grounded{0};     /*!< Frames on the ground, however it moves */
    };

    /* The dead lie where they fell: on the ground still, but in no one's
     * way, not pushed about, and out of the line of fire. Once settled they
     * are still until a blast throws them */
    void lay_down_corpses(Proxy& p)
    {
        for(auto& [id, body] : m_bodies)
        {
            btRigidBody* const rigid = body.world_body.get();
            if(!body.is_biped() || !rigid)
                continue;
            auto const* status = p.template get<BipedStatus>(id);
            bool const  dead   = status && status->dead;
            auto const  laid   = m_corpses.find(id);
            bool const lying = laid != m_corpses.end() && laid->second.body == rigid;
            if(dead && lying && !laid->second.frozen && rigid->getInvMass() > 0.f &&
               on_ground(*rigid, true) &&
               (settled(laid->second, rigid->getWorldTransform().getOrigin()) ||
                ++laid->second.grounded >= corpse_rest_frames))
                freeze(id, laid->second);
            if(dead == lying)
                continue;
            if(lying && laid->second.frozen)
                thaw(id, laid->second);
            m_world->removeRigidBody(rigid);
            if(auto* hulls = hulls_t::of(rigid->getCollisionShape()))
                hulls->lying = dead;
            if(dead)
                m_corpses[id] = {.body = rigid};
            else
                m_corpses.erase(id);
            /* Walking bodies glide; the dead drag and come to rest */
            rigid->setFriction(dead ? corpse_friction : 0.f);
            rigid->setRollingFriction(dead ? corpse_rolling_friction : 0.f);
            rigid->setDamping(dead ? corpse_damping : 0.f, dead ? corpse_damping : 0.f);
            add_to_world(*rigid, body.group);
        }
        std::erase_if(m_corpses, [this](auto const& c) { return !m_bodies.contains(c.first); });
    }

    /* Barely moved for a while; resting contacts jitter, so not by speed */
    static bool settled(corpse_t& corpse, btVector3 const& at)
    {
        if((at - corpse.anchor).length2() > settled_drift * settled_drift)
        {
            corpse.anchor = at;
            corpse.still  = 0;
            return false;
        }
        return ++corpse.still >= settled_frames;
    }

    void freeze(u64 id, corpse_t& corpse)
    {
        corpse.mass   = 1.f / m_bodies.at(id).world_body->getInvMass();
        corpse.frozen = true;
        set_carried(id, true, 0.f);
        /* Nothing moves it until it is thawed, so its contacts need no
         * stepping; rays still find it */
        m_bodies.at(id).world_body->forceActivationState(ISLAND_SLEEPING);
    }

    /* Thrown, it flies in the bind shape: posed, it meets the ground badly */
    void thaw(u64 id, corpse_t& corpse)
    {
        corpse.frozen   = false;
        corpse.still    = 0;
        corpse.grounded = 0;
        auto& body = m_bodies.at(id);
        if(!body.child_bones.empty())
        {
            auto* compound = static_cast<btCompoundShape*>(body.world_shape.get());
            for(int i = 0; i < compound->getNumChildShapes(); i++)
                compound->updateChildTransform(i, btTransform::getIdentity(), false);
            compound->recalculateLocalAabb();
        }
        set_carried(id, false, corpse.mass);
    }

    void add_to_world(btRigidBody& body, Physics::BodyCreationShape::group_t group)
    {
        using filter = btBroadphaseProxy::CollisionFilterGroups;
        int constexpr all = filter::AllFilter;
        /* A kinematic body's speed is how far it went since its last step:
         * from where it is put, not from the origin it was made at */
        body.setInterpolationWorldTransform(body.getWorldTransform());
        body.setInterpolationLinearVelocity(btVector3(0, 0, 0));
        body.setInterpolationAngularVelocity(btVector3(0, 0, 0));
        /* Only the level holds a corpse up, however it comes back */
        if(std::any_of(m_corpses.begin(), m_corpses.end(), [&body](auto const& c) {
               return c.second.body == &body;
           }))
        {
            m_world->addRigidBody(&body, filter::DebrisFilter, filter::StaticFilter);
            return;
        }
        switch(group)
        {
        case Physics::BodyCreationShape::AnyGroup:
            m_world->addRigidBody(&body);
            break;
        case Physics::BodyCreationShape::Character:
            m_world->addRigidBody(
                &body, filter::CharacterFilter, all ^ filter::DebrisFilter);
            break;
        case Physics::BodyCreationShape::Swarm:
            /* Shots, vehicles and the level still meet it */
            m_world->addRigidBody(
                &body, filter::CharacterFilter, all ^ filter::DebrisFilter ^ filter::CharacterFilter);
            break;
        case Physics::BodyCreationShape::Vehicle:
            m_world->addRigidBody(
                &body, filter::DefaultFilter, all ^ filter::DebrisFilter);
            break;
        case Physics::BodyCreationShape::Grounded:
            /* Mass points carry it and meet the level for it, as Halo's do;
             * the coll hull sits so low it caught the ground on every bump,
             * a jolt or a stall each time. It still meets other bodies */
            m_world->addRigidBody(
                &body, filter::DefaultFilter,
                all ^ filter::DebrisFilter ^ filter::StaticFilter);
            break;
        case Physics::BodyCreationShape::Item:
            m_world->addRigidBody(
                &body,
                filter::DebrisFilter,
                filter::StaticFilter | filter::DebrisFilter);
            break;
        }
    }

    /* Sleeping bodies are not woken when the static mesh under them is
     * swapped — a resting probe would freeze mid-air over new terrain.
     * Wake everything after any static-world change. */
    void wake_dynamic_bodies()
    {
        auto& bodies = m_world->getNonStaticRigidBodies();
        for(int i = 0; i < bodies.size(); ++i)
            bodies[i]->activate(true);
    }

    /* Adopt a shape built on a worker thread (see BodyCreationPrebuilt) —
     * main-thread cost is one rigid-body alloc + broadphase insert. */
    void adopt_body(Physics::BodyCreationPrebuilt&& body_create)
    {
        remove_body(body_create.entity_id);

        entity_body& body = m_bodies[body_create.entity_id];
        body.mesh_iface   = std::move(body_create.mesh_iface);
        body.world_shape  = std::move(body_create.shape);
        body.keep_alive   = std::move(body_create.keep_alive);
        body.triangle_materials = std::move(body_create.triangle_materials);

        btRigidBody::btRigidBodyConstructionInfo info{
            0.f,
            nullptr,
            body.world_shape.get(),
        };
        body.world_body = std::make_unique<btRigidBody>(info);
        m_ray_sets_stale = true;
        body.world_body->setFriction(1.f);
        body.world_body->setUserPointer(
            reinterpret_cast<void*>(
                static_cast<uintptr_t>(body_create.entity_id)));
        m_world->addRigidBody(body.world_body.get());
        wake_dynamic_bodies();
    }

    void remove_body(u64 entity_id)
    {
        auto it = m_bodies.find(entity_id);
        if(it == m_bodies.end())
            return;
        m_passing.erase(entity_id);
        m_scripted.erase(entity_id);
        m_recorded.erase(entity_id);
        forget_apart(it->second);
        detach(it->second);
        /* Give the debug-marker slot back so repeated join/leave (netcode
         * testing) or body rebuilds don't permanently eat buffer space. */
        if(m_markers)
            m_markers->release_strip(it->second.debug_slot);
        m_bodies.erase(it);
        m_seated.erase(entity_id);
        m_ray_sets_stale = true;
        wake_dynamic_bodies();
    }

    /* The BSP world mesh, or a static body adopted from elsewhere (RS2
     * regions, Halo 2 collision) */
    bool has_ground(BSPCache<V> const& cache) const
    {
        if(m_world_body)
            return true;
        /* A section's mesh on its way: the scenery's static bodies are no
         * floor to make bodies on */
        if(!cache.sections.empty())
            return false;
        return has_static_body();
    }

    bool has_static_body() const
    {
        for(auto const& [_, body] : m_bodies)
            if(body.world_body && body.world_body->getInvMass() == 0.f)
                return true;
        return false;
    }

    void reset_world()
    {
        cDebug("physics: resetting world for map change");
        if(m_world_body)
        {
            m_world->removeRigidBody(m_world_body.get());
            m_world_body.reset();
            clear_bounds();
        }
        if(m_probe_body)
        {
            m_world->removeRigidBody(m_probe_body.get());
            m_probe_body.reset();
        }
        m_world_shape.reset();
        m_mesh_iface.reset();
        m_triangles.clear();
        m_tri_surface.clear();
        for(auto& [entity, body] : m_bodies)
        {
            detach(body);
            if(m_markers)
                m_markers->release_strip(body.debug_slot);
        }
        m_bodies.clear();
        m_player_bodies.clear();
        m_ray_sets_stale = true;
        m_object_bodies.clear();
        m_object_sections.clear();
        m_world_item = nullptr;
        /* Bodies are gone; holders no longer carry anything */
        m_grabs.clear();
        m_grab_requests.clear();
        m_reset_holders = true;
        m_built_section = -2;
    }

    void add_impulse(Physics::Impulse const& impulse)
    {
        auto body_it = m_bodies.find(impulse.entity_id);
        if(body_it == m_bodies.end())
            return;
        cDebug(
            "Applying impulse of {} to {}", impulse.impulse, impulse.entity_id);
        entity_body& body = (*body_it).second;
        body.world_body->activate(true);
        body.world_body->applyCentralImpulse(
            btVector3(impulse.impulse.x, impulse.impulse.y, impulse.impulse.z));
    }

    /* Only bodies simulated here are thrown; whoever simulates the rest
     * throws them. A walking player keeps the push as carried momentum */
    /* The level's structure between two points, off the surface `a` sits on */
    bool walled(btVector3 const& a, btVector3 const& b) const
    {
        btVector3 const along = b - a;
        if(!m_world_body || along.length2() < 1e-6f)
            return false;
        btVector3 const from = a + along.normalized() * blast_start;
        struct ray_t : btCollisionWorld::ClosestRayResultCallback
        {
            btCollisionObject const* world{};
            using ClosestRayResultCallback::ClosestRayResultCallback;
            bool needsCollision(btBroadphaseProxy* proxy) const override
            {
                return proxy->m_clientObject == world && ClosestRayResultCallback::needsCollision(proxy);
            }
        } ray(from, b);
        ray.world = m_world_body.get();
        m_world->rayTest(from, b, ray);
        return ray.hasHit();
    }
    static constexpr f32 blast_start = .02f; /* wu */

    void push(Physics::Blast const& blast)
    {
        btVector3 const at(blast.position.x, blast.position.y, blast.position.z);
        f32 const       inner = std::min(blast.radius.x, blast.radius.y);
        for(auto& [id, body] : m_bodies)
        {
            btRigidBody* const rigid = body.world_body.get();
            auto const         corpse = m_corpses.find(id);
            bool const frozen = corpse != m_corpses.end() && corpse->second.frozen;
            if(!rigid || (blast.target && id != blast.target) ||
               (!frozen && (rigid->getInvMass() <= 0.f || rigid->isKinematicObject())))
                continue;
            btVector3 lo, hi;
            rigid->getAabb(lo, hi);
            btVector3 nearest = at;
            nearest.setMax(lo);
            nearest.setMin(hi);
            f32 const d = blast.target ? 0.f : (nearest - at).length();
            if(d > blast.radius.y && !blast.target)
                continue;
            /* A wall or floor between them shields it */
            if(!blast.target && walled(at, rigid->getCenterOfMassPosition()))
                continue;
            if(frozen)
                thaw(id, corpse->second);
            f32 const scale =
                d <= inner ? 1.f : 1.f - (d - inner) / std::max(blast.radius.y - inner, 1e-3f);
            btVector3 const centre = rigid->getCenterOfMassPosition();
            btVector3       away   = blast.target ? btVector3(blast.direction.x, blast.direction.y, blast.direction.z)
                                                  : centre - at;
            away = away.length2() > 1e-6f ? away.normalized() : btVector3(0, 0, 1);
            /* The dead, and bipeds on their feet, are thrown with a lift: up
             * off a blast below, pressed down and back by one above */
            bool const upright = rigid->getAngularFactor().length2() == 0.f;
            if((corpse != m_corpses.end() || upright) && blast.speed > 0.f)
                away = (away + btVector3(0, 0, blast_lift)).normalized();
            btVector3 const change = away * (blast.speed * scale);
            rigid->activate(true);
            if(m_player_bodies.contains(id) && !m_corpses.contains(id))
            {
                body.carried += btVector3(change.x(), change.y(), 0.f);
                rigid->setLinearVelocity(
                    rigid->getLinearVelocity() + btVector3(0.f, 0.f, change.z()));
                continue;
            }
            /* Struck on the near side, so it tumbles away; heavier than a
             * ghost, it moves less */
            f32 const heavy = std::min(1.f, blast_full_mass * rigid->getInvMass());
            rigid->applyImpulse(change * heavy / rigid->getInvMass(), nearest - centre);
        }
    }

    void steer(Physics::Drive const& drive)
    {
        auto it = m_bodies.find(drive.vehicle);
        if(it == m_bodies.end() || !it->second.action)
            return;
        it->second.world_body->activate(true);
        it->second.action->steer(
            drive.throttle,
            drive.steer,
            btVector3(drive.aim.x, drive.aim.y, drive.aim.z),
            drive.lift,
            drive.brake,
            drive.recorded);
    }

    /* The structure BSP surface along a ray, and its collision material */
    /* A world mesh triangle's collision material (a shader) */
    bool surface_invisible(int triangle) const
    {
        if(!m_world_item || triangle < 0 ||
           static_cast<size_t>(triangle) >= m_tri_surface.size())
            return false;
        u32 const surface = m_tri_surface[triangle];
        return surface < m_world_item->coll_surfaces.size() &&
               (m_world_item->coll_surfaces[surface].flags &
                blam::collision::surface::invisible);
    }

    bool surface_climbable(int triangle) const
    {
        if(!m_world_item || triangle < 0 ||
           static_cast<size_t>(triangle) >= m_tri_surface.size())
            return false;
        u32 const surface = m_tri_surface[triangle];
        return surface < m_world_item->coll_surfaces.size() &&
               (m_world_item->coll_surfaces[surface].flags &
                blam::collision::surface::climbable);
    }

    /* A world mesh triangle's unit normal, either way up */
    std::optional<btVector3> face_normal(int triangle) const
    {
        if(!m_world_item || triangle < 0 ||
           static_cast<size_t>(triangle) * 3 + 2 >= m_triangles.size())
            return std::nullopt;
        /* While a section switch is under way the item can be emptied
         * before the mesh built from it is torn down */
        for(int i = 0; i < 3; i++)
            if(static_cast<size_t>(m_triangles[triangle * 3 + i]) >= m_world_item->coll_vertices.size())
                return std::nullopt;
        auto corner = [this, triangle](int i) {
            auto const& p = m_world_item->coll_vertices[m_triangles[triangle * 3 + i]].point;
            return btVector3(p.x, p.y, p.z);
        };
        btVector3 const n = (corner(1) - corner(0)).cross(corner(2) - corner(0));
        if(n.length2() < 1e-12f)
            return std::nullopt;
        return n.normalized();
    }

    struct footing_t
    {
        bool steep{false};    /*!< On ground too steep for it */
        bool walkable{false}; /*!< On ground it may stand on */

        bool sliding() const
        {
            return steep && !walkable;
        }
    };

    /* Takes from `vel` what walks it into world ground steeper than it may
     * climb, keeping what slides it off */
    template<typename Body>
    footing_t hold_off_steep(Body const& body, btVector3& vel) const
    {
        footing_t out;
        if(body.slope_up <= 0.f || (!m_world_body && !has_static_body()))
            return out;
        btRigidBody const* self    = body.world_body.get();
        btVector3 const    current = self->getLinearVelocity();
        for(btPersistentManifold const* manifold : contacts_of(*self))
        {
            bool const first = manifold->getBody0() == self;
            auto const* other = first ? manifold->getBody1() : manifold->getBody0();
            if(!other->hasContactResponse())
                continue;
            for(int j = 0; j < manifold->getNumContacts(); j++)
            {
                auto const& point = manifold->getContactPoint(j);
                if(point.getDistance() > ground_contact_slop)
                    continue;
                btVector3 n = (first ? 1.f : -1.f) * point.m_normalWorldOnB;
                /* A step's edge pushes at a slant; its faces are flat */
                if(other == m_world_body.get())
                {
                    int const tri = first ? point.m_index1 : point.m_index0;
                    if(surface_climbable(tri))
                        continue;
                    if(auto face = face_normal(tri))
                        n = face->dot(n) < 0.f ? -*face : *face;
                }
                if(n.z() >= body.slope_up)
                    out.walkable = true;
                else if(n.z() > steep_wall_up)
                {
                    out.steep            = true;
                    btVector3 const away = btVector3(n.x(), n.y(), 0.f).normalized();
                    f32 const       keep = std::max(0.f, f32(current.dot(away)));
                    if(f32 const along = vel.dot(away); along < keep)
                        vel += (keep - along) * away;
                }
            }
        }
        return out;
    }

    /* The level way out of a climbable wall the body touches */
    template<typename Body>
    std::optional<btVector3> ladder_at(Body const& body) const
    {
        if(!m_world_body || !body.world_body)
            return std::nullopt;
        btRigidBody const* self       = body.world_body.get();
        for(btPersistentManifold const* manifold : contacts_of(*self))
        {
            bool const first = manifold->getBody0() == self;
            if((first ? manifold->getBody1() : manifold->getBody0()) != m_world_body.get())
                continue;
            for(int j = 0; j < manifold->getNumContacts(); j++)
            {
                auto const& point = manifold->getContactPoint(j);
                int const   tri   = first ? point.m_index1 : point.m_index0;
                if(point.getDistance() > ladder_reach || !surface_climbable(tri))
                    continue;
                btVector3 n = (first ? 1.f : -1.f) * point.m_normalWorldOnB;
                /* A rung's top is stood on, its face climbed */
                if(std::abs(n.z()) > .5f)
                    continue;
                n.setZ(0.f);
                if(n.length2() > 1e-6f)
                    return n.normalized();
            }
        }
        return std::nullopt;
    }

    /* The solver turns a walk into steep ground into a climb; after each
     * step that is taken back, along with any lift it gave */
    void hold_walkers_off_steep()
    {
        for(auto& [_, body] : m_bodies)
        {
            if(body.slope_up <= 0.f || !body.world_body ||
               m_frame - body.walked_at > 1 || !body.world_body->isActive() ||
               (body.walked.isZero() && body.carried.isZero()))
                continue;
            btRigidBody& rigid = *body.world_body;
            btVector3    vel   = rigid.getLinearVelocity();
            if(!hold_off_steep(body, vel).steep)
                continue;
            if(auto before = m_before_step.find(&rigid); before != m_before_step.end())
                vel.setZ(std::min(vel.z(), std::max(f32(before->second.z()), 0.f)));
            rigid.setLinearVelocity(vel);
        }
    }

    /* A world triangle's ground friction scale for vehicles */
    f32 ground_friction(int triangle) const
    {
        if(!m_world_item || triangle < 0 || static_cast<size_t>(triangle) >= m_tri_surface.size())
            return 1.f;
        u32 const surface = m_tri_surface[triangle];
        if(surface >= m_world_item->coll_surfaces.size())
            return 1.f;
        i16 const material = m_world_item->coll_surfaces[surface].material;
        auto const& scales = m_world_item->coll_ground_friction;
        return material >= 0 && static_cast<size_t>(material) < scales.size() ? scales[material] : 1.f;
    }

    blam::tagref_t const* surface_shader(int triangle) const
    {
        if(!m_world_item || triangle < 0 ||
           static_cast<size_t>(triangle) >= m_tri_surface.size())
            return nullptr;
        u32 const surface = m_tri_surface[triangle];
        if(surface >= m_world_item->coll_surfaces.size())
            return nullptr;
        i16 const material = m_world_item->coll_surfaces[surface].material;
        auto      shaders  = m_world_item->mesh->collision_materials.data(
            m_world_item->bsp_magic);
        if(!shaders.has_value() || material < 0 ||
           static_cast<size_t>(material) >= shaders.value().size())
            return nullptr;
        return &shaders.value()[material].shader;
    }

    /* Hits strong enough to hear, one per body per cooldown. Resting and
     * sliding contacts take out far less speed per step than a landing. */
    void report_impacts()
    {
        if(!m_bus)
            return;
        auto* dispatcher = m_world->getDispatcher();
        for(int i = 0; i < dispatcher->getNumManifolds(); ++i)
        {
            btPersistentManifold const* manifold =
                dispatcher->getManifoldByIndexInternal(i);
            auto const* a = btRigidBody::upcast(manifold->getBody0());
            auto const* b = btRigidBody::upcast(manifold->getBody1());
            /* A pair asleep was not stepped, so nothing hit */
            if(!a || !b || (!a->isActive() && !b->isActive()))
                continue;
            f32 const inv_mass = a->getInvMass() + b->getInvMass();
            /* Velocity lost along the normal, toward each body */
            auto lost = [this](btRigidBody const* body, btVector3 const& n) {
                auto it = m_before_step.find(body);
                if(it == m_before_step.end())
                    return 0.f;
                return f32((body->getLinearVelocity() - it->second).dot(n));
            };
            int best  = -1;
            f32 speed = 0.f;
            for(int j = 0; j < manifold->getNumContacts(); j++)
            {
                auto const&     point = manifold->getContactPoint(j);
                /* Points from b to a */
                btVector3 const n     = point.m_normalWorldOnB;
                f32 const       s     = std::max(
                    {point.getAppliedImpulse() * inv_mass,
                     lost(a, n),
                     lost(b, -n)});
                if(s > speed)
                {
                    speed = s;
                    best  = j;
                }
            }
            if(best < 0 || speed < impact_speed)
                continue;
            /* The moving one hears it; the world has no entity */
            bool const a_world = a == m_world_body.get();
            bool const b_world = b == m_world_body.get();
            auto const* mover  = a_world ? b : a;
            auto const* other  = a_world ? a : b;
            u64 const   id     = u64(reinterpret_cast<uintptr_t>(
                mover->getUserPointer()));
            if(id == 0 || mover->getInvMass() <= 0.f ||
               m_player_bodies.contains(id))
                continue;
            if(auto body = m_bodies.find(id);
               body == m_bodies.end() ||
               m_steps - body->second.created < impact_settle)
                continue;
            if(auto last = m_last_impact.find(id);
               last != m_last_impact.end() &&
               m_steps - last->second < impact_cooldown)
                continue;
            m_last_impact[id] = m_steps;
            auto const& point = manifold->getContactPoint(best);
            btVector3 const at = point.getPositionWorldOnA();
            Physics::Impact impact{
                .entity_id = id,
                .other     = a_world || b_world
                                 ? 0
                                 : u64(reinterpret_cast<uintptr_t>(
                                       other->getUserPointer())),
                .point     = {at.x(), at.y(), at.z()},
                .speed     = speed,
                .shader    = a_world   ? surface_shader(point.m_index0)
                             : b_world ? surface_shader(point.m_index1)
                                       : nullptr,
            };
            m_impacts.push_back(impact);
        }
    }

    void probe_ground(Physics::GroundProbe const& probe)
    {
        if(!m_world_body || !m_world_item || !m_bus)
            return;
        struct closest_t : btCollisionWorld::ClosestRayResultCallback
        {
            using ClosestRayResultCallback::ClosestRayResultCallback;
            int triangle{-1};

            btScalar addSingleResult(
                btCollisionWorld::LocalRayResult& hit, bool normal_in_world)
                override
            {
                triangle = hit.m_localShapeInfo
                               ? hit.m_localShapeInfo->m_triangleIndex
                               : -1;
                return ClosestRayResultCallback::addSingleResult(
                    hit, normal_in_world);
            }
        };
        btVector3 const from(probe.from.x, probe.from.y, probe.from.z);
        btVector3 const to(probe.to.x, probe.to.y, probe.to.z);
        closest_t       ground(from, to);
        ground.m_collisionFilterMask = btBroadphaseProxy::StaticFilter;
        m_world->rayTest(from, to, ground);
        if(!ground.hasHit() || ground.m_collisionObject != m_world_body.get())
            return;
        auto const* shader = surface_shader(ground.triangle);
        if(!shader)
            return;
        btVector3 const      at = ground.m_hitPointWorld;
        Physics::Event       event{Physics::Event::GroundHit};
        Physics::GroundHit   hit{
              .entity_id = probe.entity_id,
              .user      = probe.user,
              .point     = {at.x(), at.y(), at.z()},
              .shader    = shader,
        };
        m_bus->process(event, &hit);
    }

    /* Where each living biped's body was at each tick, players' and
     * actors', for rays that look back */
    void record_bipeds(u64 tick)
    {
        auto const standing = [this](u64 id, auto const& body) {
            return body.is_biped() && body.world_body &&
                   !m_corpses.contains(id);
        };
        std::erase_if(m_biped_history, [&](auto const& e) {
            auto it = m_bodies.find(e.first);
            return it == m_bodies.end() || !standing(e.first, it->second);
        });
        for(auto const& [id, body] : m_bodies)
        {
            if(!standing(id, body))
                continue;
            auto& history = m_biped_history[id];
            history.push_back({tick, body.world_body->getWorldTransform()});
            while(history.size() > biped_history_ticks)
                history.pop_front();
        }
    }

    /* A biped's body as of `tick`, or the oldest kept */
    std::optional<btTransform> biped_at(u64 id, u64 tick) const
    {
        auto it = m_biped_history.find(id);
        if(it == m_biped_history.end() || it->second.empty())
            return std::nullopt;
        auto const& history = it->second;
        auto next = std::find_if(history.begin(), history.end(), [tick](auto const& s) {
            return s.first > tick;
        });
        return next == history.begin() ? next->second : (next - 1)->second;
    }

    /* Each corpse a ray passes before `to`, at the hull piece it meets first */
    void crossed_corpses(Physics::Raycast& ray, btVector3 const& from, btVector3 const& to)
    {
        struct first_t : btCollisionWorld::ClosestRayResultCallback
        {
            using ClosestRayResultCallback::ClosestRayResultCallback;
            int child{-1};

            btScalar addSingleResult(btCollisionWorld::LocalRayResult& hit, bool normal_in_world) override
            {
                child = hit.m_localShapeInfo ? hit.m_localShapeInfo->m_triangleIndex : -1;
                return ClosestRayResultCallback::addSingleResult(hit, normal_in_world);
            }
        };
        btTransform from_at, to_at;
        from_at.setIdentity();
        to_at.setIdentity();
        from_at.setOrigin(from);
        to_at.setOrigin(to);
        for(auto const& [id, corpse] : m_corpses)
        {
            auto it = m_bodies.find(id);
            if(id == ray.ignore || id == ray.ignore_also || it == m_bodies.end() || it->second.world_body.get() != corpse.body)
                continue;
            first_t hit(from, to);
            btCollisionWorld::rayTestSingle(
                from_at, to_at, const_cast<btRigidBody*>(corpse.body), corpse.body->getCollisionShape(),
                corpse.body->getWorldTransform(), hit);
            if(!hit.hasHit())
                continue;
            auto const& heads = it->second.child_heads;
            bool const  piece = hit.child >= 0 && static_cast<size_t>(hit.child) < it->second.child_shapes.size();
            btVector3 const at = hit.m_hitPointWorld, normal = hit.m_hitNormalWorld;
            ray.corpses.push_back({
                .entity_id = id,
                .point     = {at.x(), at.y(), at.z()},
                .normal    = {normal.x(), normal.y(), normal.z()},
                .part      = piece ? static_cast<i16>(hit.child) : i16(-1),
                .head      = piece && static_cast<size_t>(hit.child) < heads.size() && heads[hit.child],
            });
        }
    }

    void raycast(Physics::Raycast& ray)
    {
        if(!m_world)
            return;
        /* Bullet asserts on a ray it cannot normalize, e.g. a resting particle */
        Vecf3 const span = ray.to - ray.from;
        if(glm::dot(span, span) < SIMD_EPSILON * SIMD_EPSILON)
            return;
        struct closest_t : btCollisionWorld::ClosestRayResultCallback
        {
            using ClosestRayResultCallback::ClosestRayResultCallback;
            int                      triangle{-1};
            btCollisionObject const* ignore{nullptr};
            btCollisionObject const* ignore_also{nullptr};
            /* Traced separately, where they were */
            std::set<btCollisionObject const*> rewound;
            std::set<btCollisionObject const*> skip;
            /* Riders collide with nothing, and a remote player's body keeps
             * off what its owner pushes, but both are there to be hit */
            std::set<btCollisionObject const*> bipeds;
            /* Shared by every ray until a body comes or goes */
            std::unordered_set<btCollisionObject const*> const* players{nullptr};
            std::unordered_set<btCollisionObject const*> const* bounds{nullptr};
            std::unordered_map<btCollisionObject const*, btCollisionShape*> const* surfaces{nullptr};
            /* Met by their own surfaces afterwards, not the pieces that
             * stand in for them */
            mutable std::vector<btCollisionObject const*> hollow;

            bool needsCollision(btBroadphaseProxy* proxy) const override
            {
                auto const* object =
                    static_cast<btCollisionObject const*>(proxy->m_clientObject);
                if(object == ignore || object == ignore_also || rewound.contains(object) || skip.contains(object) ||
                   (bounds && bounds->contains(object)))
                    return false;
                bool const meets = (players && players->contains(object)) || bipeds.contains(object) ||
                                   (object->hasContactResponse() &&
                                    ClosestRayResultCallback::needsCollision(proxy));
                if(!meets || !surfaces || !surfaces->contains(object))
                    return meets;
                hollow.push_back(object);
                return false;
            }

            btScalar addSingleResult(
                btCollisionWorld::LocalRayResult& hit, bool normal_in_world)
                override
            {
                triangle = hit.m_localShapeInfo
                               ? hit.m_localShapeInfo->m_triangleIndex
                               : -1;
                return ClosestRayResultCallback::addSingleResult(
                    hit, normal_in_world);
            }
        };
        btVector3 const from(ray.from.x, ray.from.y, ray.from.z);
        btVector3 const to(ray.to.x, ray.to.y, ray.to.z);
        closest_t       closest(from, to);
        if(ray.structure_only && m_world_body)
        {
            btTransform from_at, to_at;
            from_at.setIdentity();
            to_at.setIdentity();
            from_at.setOrigin(from);
            to_at.setOrigin(to);
            btCollisionWorld::rayTestSingle(
                from_at, to_at, m_world_body.get(), m_world_body->getCollisionShape(),
                m_world_body->getWorldTransform(), closest);
        } else
        {
        if(auto it = m_bodies.find(ray.ignore);
           ray.ignore != 0 && it != m_bodies.end())
            closest.ignore = it->second.world_body.get();
        if(auto it = m_bodies.find(ray.ignore_also);
           ray.ignore_also != 0 && it != m_bodies.end())
            closest.ignore_also = it->second.world_body.get();
        if(std::exchange(m_ray_sets_stale, false))
        {
            m_ray_players.clear();
            m_ray_bounds.clear();
            m_ray_surfaces.clear();
            for(auto const& [_, body] : m_bodies)
                if(body.surfaces && body.world_body)
                    m_ray_surfaces.emplace(body.world_body.get(), body.surfaces->shape.get());
            for(auto const& [id, _] : m_player_bodies)
                if(auto it = m_bodies.find(id); it != m_bodies.end())
                    m_ray_players.insert(it->second.world_body.get());
            for(auto const& bound : m_bounds)
                m_ray_bounds.insert(bound.second.get());
        }
        closest.players = &m_ray_players;
        closest.bounds  = &m_ray_bounds;
        closest.surfaces = &m_ray_surfaces;
        /* Except those aboard what the ray passes through: a vehicle's
         * guns don't hit its own crew */
        for(auto const& [id, vehicle] : m_seated)
            if(auto it = m_bodies.find(id); it != m_bodies.end())
            {
                if(ray.ignore != 0 && (vehicle == ray.ignore || vehicle == ray.ignore_also))
                    closest.skip.insert(it->second.world_body.get());
                else
                    closest.bipeds.insert(it->second.world_body.get());
            }
        if(ray.rewind)
            for(auto const& [id, _] : m_biped_history)
                if(auto it = m_bodies.find(id); it != m_bodies.end())
                    closest.rewound.insert(it->second.world_body.get());
        m_world->rayTest(from, to, closest);
        for(auto const* object : closest.hollow)
        {
            btTransform from_at, to_at;
            from_at.setIdentity();
            to_at.setIdentity();
            from_at.setOrigin(from);
            to_at.setOrigin(to);
            btCollisionWorld::rayTestSingle(
                from_at, to_at, const_cast<btCollisionObject*>(object), m_ray_surfaces.at(object),
                object->getWorldTransform(), closest);
        }
        if(ray.rewind)
            for(auto const& [id, _] : m_biped_history)
            {
                auto it    = m_bodies.find(id);
                auto where = biped_at(id, id == ray.rewind_unit && ray.unit_rewind ? *ray.unit_rewind : *ray.rewind);
                if(id == ray.ignore || id == ray.ignore_also || it == m_bodies.end() || !where)
                    continue;
                /* Nowhere near the ray then */
                btVector3 const centre = where->getOrigin();
                btScalar const  along  = std::clamp((centre - from).dot(to - from) / (to - from).length2(), btScalar(0), btScalar(1));
                if((from + (to - from) * along - centre).length2() > rewind_reach * rewind_reach)
                    continue;
                btTransform from_at, to_at;
                from_at.setIdentity();
                to_at.setIdentity();
                from_at.setOrigin(from);
                to_at.setOrigin(to);
                btRigidBody const* body = it->second.world_body.get();
                btCollisionWorld::rayTestSingle(
                    from_at, to_at, const_cast<btRigidBody*>(body),
                    body->getCollisionShape(), *where, closest);
            }
        }
        if(ray.through_corpses)
            crossed_corpses(ray, from, closest.hasHit() ? closest.m_hitPointWorld : to);
        if(!closest.hasHit())
            return;
        bool const structure = closest.m_collisionObject == m_world_body.get();
        btVector3 const at     = closest.m_hitPointWorld;
        btVector3 const normal = closest.m_hitNormalWorld;
        ray.hit       = true;
        ray.fraction  = static_cast<f32>(closest.m_closestHitFraction);
        ray.point     = {at.x(), at.y(), at.z()};
        ray.normal    = {normal.x(), normal.y(), normal.z()};
        ray.entity_id = structure ? 0
                                  : u64(reinterpret_cast<uintptr_t>(
                                        closest.m_collisionObject
                                            ->getUserPointer()));
        ray.shader    = structure ? surface_shader(closest.triangle) : nullptr;
        ray.invisible = structure && surface_invisible(closest.triangle);
        /* A compound's child index stands in for the triangle */
        if(auto it = m_bodies.find(ray.entity_id);
           !structure && it != m_bodies.end() && it->second.surfaces)
        {
            auto const& [_, shape, kinds, nodes] = *it->second.surfaces;
            auto const  hit = static_cast<size_t>(std::max(closest.triangle, 0));
            if(hit < kinds.size())
                ray.material_type = kinds[hit];
            ray.part = hit < nodes.size() ? nodes[hit] : i16(0);
        } else if(!structure && it != m_bodies.end() && closest.triangle >= 0 &&
           static_cast<size_t>(closest.triangle) < it->second.child_shapes.size())
        {
            ray.part = static_cast<i16>(closest.triangle);
            auto const& heads = it->second.child_heads;
            ray.head = ray.part < static_cast<i16>(heads.size()) && heads[ray.part];
        } else if(it != m_bodies.end() && !structure && closest.triangle >= 0 &&
                  static_cast<size_t>(closest.triangle) < it->second.triangle_materials.size())
            ray.material_type = it->second.triangle_materials[closest.triangle];
    }

    /* A stride told to it this step or the one before; otherwise it is
     * standing, whatever moves it */
    template<typename Body>
    Vecf3 walking_of(Body const& body) const
    {
        if(m_frame - body.walked_at > 1)
            return {};
        return {body.walked.x(), body.walked.y(), body.walked.z()};
    }

    /* Carried momentum fades: fast against the ground, slowly in the air */
    void bleed_carried()
    {
        for(auto it = m_bodies.begin(); it != m_bodies.end(); ++it)
        {
            if(it->second.carried.isZero())
                continue;
            auto&     carried = it->second.carried;
            f32 const speed   = carried.length();
            f32 const slow =
                (on_ground(*it->second.world_body, true)
                     ? carried_ground_decel
                                                   : carried_air_decel) *
                step_seconds;
            carried = speed > slow ? carried * ((speed - slow) / speed)
                                   : btVector3(0, 0, 0);
        }
    }

    void set_linear_velocity(Physics::Velocity const& velocity)
    {
        auto body_it = m_bodies.find(velocity.entity_id);
        /* The dead don't walk */
        if(body_it == m_bodies.end() || m_corpses.contains(velocity.entity_id))
            return;
        entity_body& body = (*body_it).second;
        /* No cDebug here: biped movement sends this every frame */
        btVector3 vel(
            velocity.velocity.x, velocity.velocity.y, velocity.velocity.z);
        ride_deck(
            body,
            velocity.jump == 0.f &&
                btVector3(vel.x(), vel.y(), 0.f).length2() < 1e-4f,
            velocity.jump != 0.f);
        body.walked    = btVector3(vel.x(), vel.y(), 0.f);
        body.walked_at = m_frame;
        vel += body.carried;
        /* A flier keeps its height unless it is asked to climb */
        if(velocity.preserve_z)
            vel.setZ(m_flyers.contains(velocity.entity_id) ? 0.f : body.world_body->getLinearVelocity().z());
        /* Walking into a ladder climbs it, as fast as it walks */
        if(velocity.preserve_z && velocity.jump == 0.f && !m_flyers.contains(velocity.entity_id))
            if(auto const wall = ladder_at(body))
                if(f32 const into = -body.walked.dot(*wall); into > ladder_push)
                    vel.setZ(std::max(f32(vel.z()), into));
        bool const grounded = on_ground(*body.world_body, true);
        bool const sliding  = velocity.preserve_z && hold_off_steep(body, vel).sliding();
        /* Grip while standing still, or slopes slide it; a body on its way
         * up has just jumped and is left alone */
        bool const idle = !sliding && velocity.jump == 0.f && grounded && vel.z() < .1f &&
                          btVector3(vel.x(), vel.y(), 0.f).length2() < 1e-4f;
        body.world_body->setFriction(idle ? standing_friction : 0.f);
        if(idle)
        {
            if(velocity.rest)
            {
                body.world_body->setLinearVelocity(btVector3(0, 0, 0));
                body.world_body->forceActivationState(ISLAND_SLEEPING);
            } else if(body.world_body->isActive())
                body.world_body->setLinearVelocity(
                    btVector3(0, 0, std::min(vel.z(), 0.f)));
            return;
        }
        /* Jump needs ground, not zero Z velocity (slopes break that) */
        if(velocity.jump != 0.f && grounded && !sliding)
            vel.setZ(velocity.jump);
        body.world_body->activate(true); /* sleeping bodies ignore velocity */
        body.world_body->setLinearVelocity(vel);
    }

    void translate(Physics::Translate const& translation)
    {
        auto body_it = m_bodies.find(translation.entity_id);
        if(body_it == m_bodies.end())
            return;
        entity_body& body = (*body_it).second;
        body.world_body->activate(true);
        btTransform transform = m_world_basis;
        transform.setOrigin(btVector3(
            translation.position.x,
            translation.position.y,
            translation.position.z));
        if(!translation.preserve_momentum)
            body.world_body->setLinearVelocity(btVector3());
        body.world_body->setWorldTransform(transform);
    }

    /* Each surface's corners in winding order, fanned; a broken loop keeps
     * the corners before the break */
    void triangulate(BSPItem const& item)
    {
        Coffee::ProfContext _("Physics::triangulate()");
        auto const&         surfaces = item.coll_surfaces;

        std::vector<i32> polygon;
        for(u32 si = 0; si < surfaces.size(); si++)
        {
            polygon.clear();
            blam::collision::walk_surface(
                surfaces, item.coll_edges, si, [&](i32 v) { polygon.push_back(v); }, 32);

            for(u32 i = 2; i < polygon.size(); i++)
            {
                m_triangles.push_back(polygon[0]);
                m_triangles.push_back(polygon[i - 1]);
                m_triangles.push_back(polygon[i]);
                m_tri_surface.push_back(si);
            }
        }
    }

    /* Grid of downward rays across the section bounds; every ray is
     * traced through both the Bullet BVH and the native BSP walk, hit
     * distances compared and both paths timed. */
    void validate_raycasts(BSPItem const& item)
    {
        auto [bmin, bmax] = item.mesh->world_bounds.points();

        constexpr u32 grid    = 16;
        f32 const     z_start = bmax.z + 1.f;
        f32 const     z_end   = bmin.z - 1.f;

        u32 bullet_hits = 0, native_hits = 0, matched = 0, unmatched = 0;
        steady_clock::duration bullet_time{}, native_time{};
        f32                    max_dev = 0.f;

        for(u32 gy = 0; gy < grid; gy++)
            for(u32 gx = 0; gx < grid; gx++)
            {
                f32 x = bmin.x + (bmax.x - bmin.x) * (gx + .5f) / grid;
                f32 y = bmin.y + (bmax.y - bmin.y) * (gy + .5f) / grid;

                Vecf3 from{x, y, z_start};
                Vecf3 to{x, y, z_end};

                /* The ray starts outside the sealed world; Bullet reports
                 * every triangle crossing (including the invisible
                 * sky-seal faces), the native trace skips leading solid
                 * and reports the first empty→solid boundary. The native
                 * t must therefore coincide with *one of* Bullet's hit
                 * fractions. */
                auto b0 = steady_clock::now();
                btCollisionWorld::AllHitsRayResultCallback cb(
                    btVector3(from.x, from.y, from.z),
                    btVector3(to.x, to.y, to.z));
                m_world->rayTest(cb.m_rayFromWorld, cb.m_rayToWorld, cb);
                bullet_time += steady_clock::now() - b0;

                auto n0  = steady_clock::now();
                auto hit = item.raycast(from, to);
                native_time += steady_clock::now() - n0;

                if(cb.hasHit())
                    bullet_hits++;
                if(hit)
                {
                    native_hits++;
                    f32 best = std::numeric_limits<f32>::max();
                    for(int i = 0; i < cb.m_hitFractions.size(); i++)
                        best = std::min(
                            best, std::abs(cb.m_hitFractions[i] - hit->t));
                    if(best < 0.005f)
                    {
                        matched++;
                        max_dev = std::max(max_dev, best);
                    } else
                        unmatched++;
                }
            }

        u32 const rays      = grid * grid;
        auto      bullet_us = duration_cast<microseconds>(bullet_time).count();
        auto      native_us = duration_cast<microseconds>(native_time).count();
        cDebug(
            "physics: raycast cross-check, {} rays: bullet {} hits "
            "({} us, {:.2f} us/ray), native {} hits ({} us, {:.2f} us/ray); "
            "{} native hits matched a bullet fraction, {} unmatched, "
            "max matched deviation {:.5f}",
            rays,
            bullet_hits,
            bullet_us,
            f32(bullet_us) / rays,
            native_hits,
            native_us,
            f32(native_us) / rays,
            matched,
            unmatched,
            max_dev);
    }

    /* The debug probe sphere, for RS2-only sessions: a Halo map has no
     * use for it, and it would sit in the world's solve */
    void spawn_probe_at(Vecf3 const& pos)
    {
        if(m_probe_body)
        {
            m_world->removeRigidBody(m_probe_body.get());
            m_probe_body.reset();
        }
        if(!m_probe_shape)
            m_probe_shape = std::make_unique<btSphereShape>(probe_radius);
        btVector3 inertia;
        m_probe_shape->calculateLocalInertia(10.f, inertia);
        btRigidBody::btRigidBodyConstructionInfo info(
            10.f, nullptr, m_probe_shape.get(), inertia);
        info.m_startWorldTransform.setIdentity();
        info.m_startWorldTransform.setOrigin(btVector3(pos.x, pos.y, pos.z));
        m_probe_body = std::make_unique<btRigidBody>(info);
        m_probe_body->setActivationState(DISABLE_DEACTIVATION);
        m_probe_body->setFriction(1.f);
        m_probe_body->setRollingFriction(.3f);
        m_probe_body->setSpinningFriction(.3f);
        /* Continuous collision: the RS2 world is scaled down (world_scale)
         * so terrain tiles are tiny and the triangle mesh is infinitely
         * thin, while gravity stays at Halo scale — the sphere accelerates
         * fast enough to tunnel through the surface between substeps. Swept-
         * sphere CCD sweeps the motion each step so it can't pass through. */
        m_probe_body->setCcdMotionThreshold(probe_radius * .5f);
        m_probe_body->setCcdSweptSphereRadius(probe_radius * .8f);
        m_world->addRigidBody(m_probe_body.get());
    }

    void move_probe(Vecf3 const& pos)
    {
        // Recreate the body from scratch rather than teleporting it. A
        // setWorldTransform() teleport leaves the CCD interpolation
        // transform at the old position, so the next step sweeps the probe
        // across the whole map (old→new) and it tunnels / ends up in a bad
        // state — collision then silently fails. The fresh-spawn path is
        // known-good, so reuse it.
        cDebug("(Re)spawning physics probe at {}, {}, {}", pos.x, pos.y, pos.z);
        spawn_probe_at(pos);
    }

    std::unique_ptr<btDefaultCollisionConfiguration>     m_config;
    /* Neither side of a static or kinematic pair moves in response, yet
     * Bullet runs its narrowphase every step, e.g. a scripted unit against
     * the level mesh. Flag changes re-add the body, so pairs are rebuilt */
    struct pair_filter_t : btOverlapFilterCallback
    {
        bool needBroadphaseCollision(btBroadphaseProxy* a, btBroadphaseProxy* b) const override
        {
            if(!(a->m_collisionFilterGroup & b->m_collisionFilterMask) ||
               !(b->m_collisionFilterGroup & a->m_collisionFilterMask))
                return false;
            auto const* oa = static_cast<btCollisionObject const*>(a->m_clientObject);
            auto const* ob = static_cast<btCollisionObject const*>(b->m_clientObject);
            return !oa || !ob || !oa->isStaticOrKinematicObject() || !ob->isStaticOrKinematicObject();
        }
    } m_pair_filter;
    pill_pairs_t                                         m_pills, m_pills_near; /* outlive the dispatcher */
    std::array<pill_grounds_t, 2>                        m_grounds, m_grounds_near;
    std::unique_ptr<dispatcher_t>                        m_dispatcher;
    mutable std::unordered_map<btCollisionObject const*, contact_list_t> m_contacts;
    mutable u32                                          m_contacts_revision{0};
    std::unique_ptr<btDbvtBroadphase>                    m_broadphase;
    std::unique_ptr<btSequentialImpulseConstraintSolver> m_solver;
    std::unique_ptr<btDiscreteDynamicsWorld>             m_world;

    btTransform m_world_basis;

    std::unique_ptr<btTriangleIndexVertexArray> m_mesh_iface;
    std::unique_ptr<btBvhTriangleMeshShape>     m_world_shape;
    std::unique_ptr<btRigidBody>                m_world_body;
    std::vector<std::pair<
        std::unique_ptr<btCollisionShape>,
        std::unique_ptr<btRigidBody>>>
        m_bounds;
    bool m_open_bounds{false};
    /* Thickness of open bounds, wu */
    static constexpr f32 bounds_depth = 64.f;
    static constexpr f32 out_of_world_depth = 1.f; /* wu above the bounds floor */
    static constexpr f32 sunk_tolerance     = .02f; /* wu of feet in the ground left alone */
    static constexpr f32 sunk_most          = .5f;  /* wu; deeper is a wall or floor above, not ground */
    static constexpr u32 unstick_steps      = 3;   /* in solid this long before it is put back */
    static constexpr f32 unstick_depth      = .2f; /* wu behind a surface to count as in it */
    static constexpr u32 unstick_tries      = 3;
    std::map<u64, u64>                          m_seated; /*!< Riders and their vehicles: hit by rays though they push nothing */
    /* Player bodies and the bounds box as rays see them; the bounds box
     * only catches what falls out, nothing stands on it */
    std::unordered_set<btCollisionObject const*> m_ray_players, m_ray_bounds;
    std::unordered_map<btCollisionObject const*, btCollisionShape*> m_ray_surfaces;
    bool                                         m_ray_sets_stale{true};
    std::unique_ptr<btSphereShape>              m_probe_shape;
    std::unique_ptr<btRigidBody>                m_probe_body;

    /* A hollow body's collision model, every node of it */
    struct surfaces_t
    {
        btTriangleMesh                          mesh;
        std::unique_ptr<btBvhTriangleMeshShape> shape;
        std::vector<u16>                        materials; /*!< Per triangle */
        std::vector<i16>                        nodes;
    };

    struct entity_body
    {
        std::unique_ptr<btTriangleIndexVertexArray> mesh_iface;
        std::vector<u16> triangle_materials; /*!< An exact surface's, per triangle */
        /* Children of a compound world_shape */
        std::vector<std::unique_ptr<btTriangleMesh>>   child_meshes; /* under hollow children */
        std::vector<std::unique_ptr<btCollisionShape>> child_shapes;
        /* Hollow nodes' slabs, shared between bodies of one kind */
        std::vector<std::shared_ptr<std::vector<std::shared_ptr<btConvexHullShape>> const>> shared_shapes;
        std::shared_ptr<surfaces_t const>       surfaces; /*!< A hollow body's, what rays meet */
        std::unique_ptr<btCollisionShape>              foot; /* past the hull children */
        std::unique_ptr<btCollisionShape>               world_shape;
        std::unique_ptr<btRigidBody>                world_body;
        f32                                         scale{1.f}; /*!< Its Model's, as its shape has it */
        std::shared_ptr<void>                       keep_alive;
        /* Lazily reserved on first debug draw, released in remove_body() */
        DebugMarkers::strip_slot_t debug_slot{};
        Physics::BodyCreationShape::group_t group{
            Physics::BodyCreationShape::AnyGroup};
        bool is_biped() const
        {
            return Physics::BodyCreationShape::is_biped(group);
        }
        std::shared_ptr<MassPoints const> mass_points;
        std::unique_ptr<MassPointAction>  action;
        std::unique_ptr<TipUpAction>      tip_up;
        /* Hull children that follow the animation: their bone, their bind
         * bounds (body space) for the debug boxes, and the shift that put
         * the hull points into body space */
        std::vector<i32>                        child_bones;
        std::vector<std::pair<Vecf3, Vecf3>>    child_bounds;
        std::vector<bool>                       child_heads;
        Vecf3                                   child_offset{};
        /* Step it was made in; it settles silently for a while */
        u32 created{0};
        /* Where it was last in open space, and steps it has since been in solid */
        btTransform open_at{btTransform::getIdentity()};
        bool        has_open{false};
        u32         solid_steps{0};
        u32         rescues{0}; /*!< Times put back since last in the open by itself */
        /* Horizontal momentum kept after exiting a vehicle, or stepping off
         * a moving one */
        btVector3 carried{0, 0, 0};
        /* The stride it was last told to take, and the step it came in */
        btVector3 walked{0, 0, 0};
        u32       walked_at{0};
        /* What it stands on, and where on it, in its space */
        u64       deck{0};
        btVector3 deck_spot{0, 0, 0};
        bool      leapt{false}; /*!< Off its deck by a jump, not down yet */
        f32       crouch_seen{0.f}; /*!< Its player's crouch as last posed */
        /* Lowest point of its hulls in the bind pose, body space */
        std::optional<f32> bind_floor;
        /* Ground less upright than this it can't walk up; 0 = any */
        f32 slope_up{0.f};
    };

    /* Carried along by what it stands on, and still after stepping off;
     * standing still, it holds its spot on the deck as that turns and
     * brakes under it. A jump leaves the deck, with its speed, until it
     * comes back down */
    void ride_deck(entity_body& body, bool standing, bool jumping)
    {
        if(jumping)
            body.leapt = true;
        else if(body.leapt)
        {
            if(!on_ground(*body.world_body, true) || body.world_body->getLinearVelocity().z() > landed_rise)
                return;
            body.leapt = false;
        }
        auto const*     deck = deck_under(*body.world_body);
        btVector3 const at   = body.world_body->getCenterOfMassPosition();
        /* Standing still, a deck that leapt out from under it (a slow
         * frame, a follower's snap) is still its deck */
        if(!deck && standing && body.deck)
            if(auto it = m_bodies.find(body.deck);
               it != m_bodies.end() && it->second.world_body)
            {
                btVector3 const spot =
                    it->second.world_body->getWorldTransform() * body.deck_spot;
                if((spot - at).length2() < deck_leap * deck_leap)
                    deck = it->second.world_body.get();
            }
        if(!deck)
        {
            body.deck = 0;
            return;
        }
        u64 const id = u64(reinterpret_cast<uintptr_t>(deck->getUserPointer()));
        btTransform const& frame = deck->getWorldTransform();
        btVector3          v     = deck->getVelocityInLocalPoint(
            at - deck->getCenterOfMassPosition());
        if(jumping)
        {
            body.deck    = 0;
            body.carried = btVector3(v.x(), v.y(), 0.f);
            return;
        }
        btVector3 const drift = frame * body.deck_spot - at;
        if(standing && body.deck == id && drift.length2() < deck_reach * deck_reach)
            v += drift * deck_hold;
        /* Further than a deck leaps (its body rebuilt, flown off by a
         * recording): it stands where it is, on the deck as it is now */
        else if(standing && body.deck == id && drift.length2() < deck_leap * deck_leap)
        {
            /* Too far to be pulled back: put back on its spot */
            btTransform transform = body.world_body->getWorldTransform();
            transform.setOrigin(frame * body.deck_spot);
            body.world_body->setWorldTransform(transform);
        } else
            body.deck_spot = frame.invXform(at);
        body.deck    = id;
        body.carried = btVector3(v.x(), v.y(), 0.f);
    }

    /* Hull children take their bone's skinning matrix from the last pose,
     * so what others hit is where the limbs are drawn. A simulated body, or
     * a corpse that may be thrown, keeps its lowest point where its feet
     * were, so a pose never digs it into the ground */
    void pose_hulls(Proxy& p)
    {
        std::vector<btTransform> posed;
        for(auto& [entity, body] : m_bodies)
        {
            if(body.child_bones.empty())
                continue;
            auto* compound =
                static_cast<btCompoundShape*>(body.world_shape.get());
            auto const* anim = p.template get<AnimationPlayback>(entity);
            Matf4 const to   = glm::translate(Matf4(1), body.child_offset);
            Matf4 const from = glm::translate(Matf4(1), -body.child_offset);
            bool const  simulated = !body.world_body->isStaticOrKinematicObject();
            bool const  corpse    = m_corpses.contains(entity);
            if(simulated && corpse)
                continue;
            /* What flies has no feet to keep on the floor */
            bool const  lifted    = (simulated || corpse) && !m_flyers.contains(entity);
            f32         floor     = std::numeric_limits<f32>::max();
            posed.clear();
            for(size_t i = 0; i < body.child_bones.size(); i++)
            {
                i32 const bone = body.child_bones[i];
                Matf4 const skin =
                    anim && bone >= 0 &&
                            static_cast<size_t>(bone) < anim->pose.size()
                        ? anim->pose[bone]
                        : Matf4(1);
                Matf4 const m = to * skin * from;
                btTransform t;
                t.setFromOpenGLMatrix(glm::value_ptr(m));
                posed.push_back(t);
                if(lifted)
                    floor = std::min(floor, lowest(*compound->getChildShape(static_cast<int>(i)), t));
            }
            /* The foot, past the hull pieces, stays put */
            for(int i = static_cast<int>(posed.size()); lifted && i < compound->getNumChildShapes(); i++)
                floor = std::min(floor, lowest(*compound->getChildShape(i), compound->getChildTransform(i)));
            if(lifted && !body.bind_floor)
            {
                body.bind_floor = std::numeric_limits<f32>::max();
                for(int i = 0; i < compound->getNumChildShapes(); i++)
                    *body.bind_floor = std::min(
                        *body.bind_floor,
                        lowest(*compound->getChildShape(i),
                               i < static_cast<int>(posed.size()) ? btTransform::getIdentity()
                                                                  : compound->getChildTransform(i)));
            }
            btVector3 const lift(0, 0, lifted ? *body.bind_floor - floor : 0.f);
            /* A player crouched fits under what its tag's crouching height
             * does, whatever its crouch pose keeps up */
            auto const* info = p.template get<PlayerInfo>(entity);
            /* Crouched in the air it tucks its legs: the feet come up and
             * the head stays, as Halo's crouch jump */
            if(info && simulated)
            {
                f32 const change = info->crouch - std::exchange(body.crouch_seen, info->crouch);
                /* A body just leaving the ground on a jump counts as up */
                bool const airborne = !on_ground(*body.world_body, true) ||
                                      body.world_body->getLinearVelocity().z() > takeoff_speed;
                if(change != 0.f && airborne)
                {
                    btTransform t = body.world_body->getWorldTransform();
                    t.setOrigin(t.getOrigin() + btVector3(0, 0, change * (info->biped.height - info->biped.crouch_height)));
                    body.world_body->setWorldTransform(t);
                }
            }
            f32 const   top  = info && info->crouch > 0.f
                                   ? body.child_offset.z + glm::mix(info->biped.height, info->biped.crouch_height, info->crouch)
                                   : std::numeric_limits<f32>::max();
            if(!simulated && !corpse && !info)
                carry_riders(*body.world_body, *compound, posed);
            /* Only the hull pieces move; the foot keeps its place */
            for(size_t i = 0; i < posed.size(); i++)
            {
                posed[i].setOrigin(posed[i].getOrigin() + lift);
                btVector3 lo, hi;
                compound->getChildShape(static_cast<int>(i))->getAabb(posed[i], lo, hi);
                if(hi.z() > top)
                    posed[i].setOrigin(posed[i].getOrigin() - btVector3(0, 0, hi.z() - top));
                compound->updateChildTransform(static_cast<int>(i), posed[i], false);
            }
            compound->recalculateLocalAabb();
            /* The step only refits bodies that are awake; a sleeping corpse
             * still gets posed, and rays must find its new extent */
            if(!body.world_body->isActive())
                m_world->updateSingleAabb(body.world_body.get());
        }
    }

    /* A device's pieces are put where its pose says, which neither wakes
     * nor lifts a body at rest on them: each rides along with the piece
     * under it, as on a lift */
    void carry_riders(btRigidBody& device, btCompoundShape const& compound, std::vector<btTransform> const& posed)
    {
        bool moved = false;
        for(size_t i = 0; i < posed.size() && !moved; i++)
        {
            btTransform const& was = compound.getChildTransform(static_cast<int>(i));
            moved = !(posed[i].getOrigin() - was.getOrigin()).fuzzyZero() || !(posed[i].getBasis() == was.getBasis());
        }
        if(!moved)
            return;
        /* Contacts are kept in the device's frame, which the pieces don't
         * move: left alone, they hold a rider up where the floor was */
        m_world->getBroadphase()->getOverlappingPairCache()->cleanProxyFromPairs(
            device.getBroadphaseHandle(), m_world->getDispatcher());
        btTransform const& world = device.getWorldTransform();
        btVector3          dlo, dhi;
        device.getAabb(dlo, dhi);
        for(auto& [id, rider] : m_bodies)
        {
            btRigidBody& body = *rider.world_body;
            if(&body == &device || body.isStaticOrKinematicObject())
                continue;
            btVector3 lo, hi;
            body.getAabb(lo, hi);
            if(!TestAabbAgainstAabb2(lo - btVector3(0, 0, ground_probe_down), hi, dlo, dhi))
                continue;
            /* Down from its middle, so a floor that rose into its feet counts */
            btVector3 const centre = (lo + hi) * .5f;
            btVector3 const to(centre.x(), centre.y(), lo.z() - ground_probe_down);
            btCollisionWorld::ClosestRayResultCallback hit(centre, to);
            btCollisionWorld::rayTestSingle(
                btTransform(btQuaternion::getIdentity(), centre),
                btTransform(btQuaternion::getIdentity(), to),
                &device,
                device.getCollisionShape(),
                world,
                hit);
            if(!hit.hasHit())
                continue;
            btVector3 const under = world.invXform(hit.m_hitPointWorld);
            for(size_t i = 0; i < posed.size(); i++)
            {
                btTransform const& was = compound.getChildTransform(static_cast<int>(i));
                btVector3          plo, phi;
                compound.getChildShape(static_cast<int>(i))->getAabb(was, plo, phi);
                if(!TestPointAgainstAabb2(plo - btVector3(.05f, .05f, .05f), phi + btVector3(.05f, .05f, .05f), under))
                    continue;
                btTransform const step = world * posed[i] * was.inverse() * world.inverse();
                btTransform       t    = body.getWorldTransform();
                btVector3 const   to_at = step * t.getOrigin();
                /* Feet below the floor come up onto it */
                f32 const feet  = lo.z() + (to_at - t.getOrigin()).z();
                f32 const floor = (step * hit.m_hitPointWorld).z();
                t.setOrigin(to_at + btVector3(0, 0, std::max(floor - feet, 0.f)));
                body.setWorldTransform(t);
                body.activate(true);
                break;
            }
        }
    }

    static f32 lowest(btCollisionShape const& shape, btTransform const& t)
    {
        btVector3 lo, hi;
        shape.getAabb(t, lo, hi);
        return lo.z();
    }

    /* A box around each posed hull piece, red for the head */
    template<class P>
    void draw_hulls(P& p, DebugMarkers& markers)
    {
        size_t used = 0;
        for(auto& [entity, body] : m_bodies)
        {
            if(body.child_bones.empty())
                continue;
            auto const* compound =
                static_cast<btCompoundShape const*>(body.world_shape.get());
            btTransform const& world = body.world_body->getWorldTransform();
            for(size_t i = 0; i < body.child_bounds.size(); i++)
            {
                auto const* marker = hull_marker(p, markers, used++);
                if(!marker)
                    return;
                btTransform const piece = world * compound->getChildTransform(i);
                auto box = DebugMarkers::box_vertices(
                    body.child_bounds[i].first, body.child_bounds[i].second);
                for(auto& v : box)
                {
                    btVector3 const w = piece * btVector3(v.x, v.y, v.z);
                    v                 = {w.x(), w.y(), w.z()};
                }
                markers.put_strip(
                    marker->vert_offset,
                    marker->color_idx,
                    box,
                    body.child_heads[i] ? Vecf3{1.f, .2f, .2f}
                                        : Vecf3{0.f, 1.f, 1.f});
            }
        }
        /* Spare markers collapse to a point */
        std::array<Vecf3, 16> const none{};
        for(; used < m_hull_markers.size(); used++)
            markers.put_strip(
                m_hull_markers[used].slot.vert_offset,
                m_hull_markers[used].slot.color_idx,
                none,
                Vecf3{});
    }

    /* The n-th pooled marker, made on demand; entities do not outlive a
     * map change, so a vanished one is remade */
    template<class P>
    DebugMarkers::strip_slot_t const* hull_marker(
        P& p, DebugMarkers& markers, size_t n)
    {
        if(n < m_hull_markers.size() &&
           !p.template get<DebugDraw>(m_hull_markers[n].entity))
        {
            for(size_t i = n; i < m_hull_markers.size(); i++)
                markers.release_strip(m_hull_markers[i].slot);
            m_hull_markers.resize(n);
        }
        if(n < m_hull_markers.size())
            return &m_hull_markers[n].slot;
        auto slot = markers.acquire_strip(16);
        if(!slot.valid())
            return nullptr;
        compo::EntityRecipe recipe;
        recipe.components = {compo::type_hash_v<DebugDraw>()};
        auto       ent    = p.create_entity(recipe);
        DebugDraw& draw   = ent.template get<DebugDraw>();
        draw.data.arrays  = {
             .count  = slot.vert_count,
             .offset = slot.vert_offset,
        };
        draw.color_ptr = slot.color_idx;
        m_hull_markers.push_back({ent.id(), slot});
        return &m_hull_markers.back().slot;
    }

    struct hull_marker_t
    {
        u64                        entity{0};
        DebugMarkers::strip_slot_t slot{};
    };
    std::vector<hull_marker_t> m_hull_markers;

    /* Its body goes: what it was letting pass through it is released
     * again, to pass through the one that replaces it */
    void forget_apart(entity_body& body)
    {
        auto* gone = body.world_body.get();
        if(!gone)
            return;
        std::erase_if(m_apart, [this, gone](auto const& pair) {
            if(pair.first != gone && pair.second != gone)
                return false;
            auto* other = pair.first == gone ? pair.second : pair.first;
            other->setIgnoreCollisionCheck(gone, false);
            if(auto const id = reinterpret_cast<uintptr_t>(other->getUserPointer()))
                m_released.emplace_back(id, reinterpret_cast<uintptr_t>(gone->getUserPointer()));
            return true;
        });
    }

    /* Out of the world, ahead of the body and its shapes going */
    void detach(entity_body& body)
    {
        if(body.action)
            m_world->removeAction(body.action.get());
        body.action.reset();
        if(body.tip_up)
            m_world->removeAction(body.tip_up.get());
        body.tip_up.reset();
        if(body.world_body)
            m_world->removeRigidBody(body.world_body.get());
    }

    std::map<u64, entity_body> m_bodies;
    /* Bodies of the dead, as laid down */
    std::map<u64, corpse_t> m_corpses;

    struct player_body_t
    {
        bool                      kinematic{};
        u64                       riding{}; /*!< The vehicle, 0 on foot */
        PlayerInfo::biped_shape_t shape{};
    };

    std::map<u64, player_body_t> m_player_bodies;
    std::shared_ptr<PhysicsBus::queue_type<Physics::Blast>> m_blast_queue;
    bool m_reorder{false}; /*!< A world was put back: start Bullet's order over */
    std::vector<Physics::Blast>                             m_blasts;
    /* Biped bodies by tick, oldest first */
    using biped_sample_t = std::pair<u64, btTransform>;
    std::map<u64, std::deque<biped_sample_t>> m_biped_history;
    static constexpr size_t biped_history_ticks = TickClock::rate * 6 / 5;
    static constexpr btScalar rewind_reach = 4; /* Past any biped's hull from its origin */
    std::map<u64, ObjectPhysics::authority_t> m_object_bodies;
    /* The section an object's body was made in */
    std::map<u64, i16> m_object_sections;
    std::map<u64, Vecf3> m_carried_at; /* where a script-moved body was put last frame */
    f32                  m_frame_seconds{0.f};
    /* The section the world mesh was built from */
    BSPItem const* m_world_item{nullptr};

    /* Forge grabs, by holder */
    struct grab_t
    {
        u64         object{0};
        btTransform relative; /*!< Object in camera space */
        btVector3   velocity{0, 0, 0}; /*!< Over the last step */
    };
    static constexpr f32           hull_margin  = .005f;
    static constexpr f32           slab_thickness = .08f; /*!< A hollow node's walls, inward from each surface */
    static constexpr size_t        piece_faces    = 48;   /*!< At most these surfaces in one piece of a hollow node */
    static constexpr f32           piece_size     = .6f;  /*!< And no wider than this */
    static constexpr u32           piece_depth    = 6;    /*!< Yet split at most so often: 64 pieces */
    /* With more surfaces than this those pieces are too coarse, and fill a
     * Pelican's cabin: pieces grow from surface to surface instead */
    static constexpr size_t        grown_faces    = 600;
    /* A node with both keeps the coarse pieces for vehicles and the ground,
     * hull against hull being slow with many, the grown for who walks in */
    enum class piece_t : int
    {
        none = -1, /*!< As Bullet leaves it: bipeds, items */
        whole,     /*!< Of a vehicle, for anything */
        coarse,
        grown,
    };
    static bool pieces_meet(btCollisionShape const* a, btCollisionShape const* b)
    {
        auto const piece  = [](btCollisionShape const* s) { return static_cast<piece_t>(s->getUserIndex()); };
        auto const inside = [&](btCollisionShape const* s) { return piece(s) == piece_t::none && !s->isConcave(); };
        for(auto const& [self, other] : {std::pair{a, b}, std::pair{b, a}})
            if((piece(self) == piece_t::coarse && inside(other)) || (piece(self) == piece_t::grown && !inside(other)))
                return false;
        return true;
    }
    static constexpr f32           grown_rise     = .05f; /*!< wu a piece may stand out from its own surfaces */
    static constexpr f32           grown_cover    = .8f;  /*!< Share of its outline its surfaces fill, so doorways stay open */
    static constexpr f32           grown_bend     = .5f;  /*!< Cosine its surfaces may turn from the first */

    /* A hollow node cut into small convex pieces: its surfaces split in
     * space until each piece is small, each piece the hull of its surfaces
     * and their inward slabs. Openings wider than a piece stay open. Built
     * once per node and offset while any body holds them */
    using slabs_t = std::vector<std::shared_ptr<btConvexHullShape>>;
    std::map<std::tuple<void const*, f32, f32, f32>, std::weak_ptr<slabs_t const>> m_slabs;

    /* Area within the convex outline of some points */
    static f32 outline_area(std::vector<Vecf2> points)
    {
        std::sort(points.begin(), points.end(), [](Vecf2 const& a, Vecf2 const& b) {
            return a.x != b.x ? a.x < b.x : a.y < b.y;
        });
        auto const turn = [](Vecf2 const& o, Vecf2 const& a, Vecf2 const& b) {
            return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
        };
        f32        twice = 0.f;
        auto const half  = [&](auto begin, auto end) {
            std::vector<Vecf2> chain;
            for(auto it = begin; it != end; ++it)
            {
                while(chain.size() > 1 && turn(chain[chain.size() - 2], chain.back(), *it) <= 0.f)
                    chain.pop_back();
                chain.push_back(*it);
            }
            for(size_t i = 1; i < chain.size(); i++)
                twice += chain[i - 1].x * chain[i].y - chain[i].x * chain[i - 1].y;
        };
        half(points.begin(), points.end());
        half(points.rbegin(), points.rend());
        return std::abs(twice) / 2.f;
    }

    /* Pieces of a hollow node, each grown over neighbouring surfaces from
     * the largest left while it stays in front of none of them */
    template<typename Faces, typename Add>
    static void grow_pieces(Faces const& faces, Add&& add_hull)
    {
        auto const corner = [](Vecf3 const& pt) {
            return std::array<i32, 3>{
                static_cast<i32>(std::lround(pt.x * 500.f)),
                static_cast<i32>(std::lround(pt.y * 500.f)),
                static_cast<i32>(std::lround(pt.z * 500.f))};
        };
        std::map<std::array<i32, 3>, std::vector<u32>> around;
        std::vector<u32>                               order(faces.size());
        for(u32 i = 0; i < faces.size(); i++)
        {
            order[i] = i;
            for(size_t k = 0; k < faces[i].points.size(); k += 2)
                around[corner(faces[i].points[k])].push_back(i);
        }
        std::sort(order.begin(), order.end(), [&faces](u32 a, u32 b) { return faces[a].area > faces[b].area; });
        auto const in_front = [](auto const& points, auto const& face) {
            f32 const plane = glm::dot(face.normal, face.centre) + grown_rise;
            return std::any_of(points.begin(), points.end(), [&](Vecf3 const& pt) {
                return glm::dot(face.normal, pt) > plane;
            });
        };
        std::vector<bool> used(faces.size(), false);
        for(u32 first : order)
        {
            if(used[first])
                continue;
            Vecf3 const n = faces[first].normal;
            Vecf3 const a = glm::normalize(glm::cross(n, std::abs(n.x) < .7f ? Vecf3(1, 0, 0) : Vecf3(0, 1, 0)));
            Vecf3 const b = glm::cross(n, a);

            std::vector<u32>   members;
            std::vector<Vecf3> points;
            std::vector<Vecf2> outline;
            f32                area = 0.f;
            auto const         join = [&](u32 i) {
                used[i] = true;
                members.push_back(i);
                points.insert(points.end(), faces[i].points.begin(), faces[i].points.end());
                for(size_t k = 0; k < faces[i].points.size(); k += 2)
                    outline.emplace_back(glm::dot(faces[i].points[k], a), glm::dot(faces[i].points[k], b));
                area += faces[i].area * glm::dot(faces[i].normal, n);
            };
            auto const fits = [&](u32 i) {
                auto const& face = faces[i];
                f32 const   bend = glm::dot(face.normal, n);
                if(bend < grown_bend || in_front(points, face) ||
                   std::any_of(members.begin(), members.end(), [&](u32 m) { return in_front(face.points, faces[m]); }))
                    return false;
                auto with = outline;
                for(size_t k = 0; k < face.points.size(); k += 2)
                    with.emplace_back(glm::dot(face.points[k], a), glm::dot(face.points[k], b));
                return area + face.area * bend >= grown_cover * outline_area(std::move(with));
            };
            join(first);
            for(size_t at = 0; at < members.size(); at++)
                for(size_t k = 0; k < faces[members[at]].points.size(); k += 2)
                    for(u32 next : around[corner(faces[members[at]].points[k])])
                        if(!used[next] && members.size() < piece_faces && fits(next))
                            join(next);
            add_hull(points);
        }
    }

    std::map<std::tuple<void const*, f32, f32, f32>, std::weak_ptr<surfaces_t const>> m_surfaces;

    /* Built once per geometry and offset while any body holds them */
    std::shared_ptr<surfaces_t const> surfaces_of(CollisionGeometry const& geometry, Vecf3 const& offset)
    {
        auto& cached = m_surfaces[std::tuple{static_cast<void const*>(geometry.triangles.data()), offset.x, offset.y, offset.z}];
        if(auto held = cached.lock())
            return held;
        auto       built = std::make_shared<surfaces_t>();
        auto const pt    = [&](size_t i) {
            Vecf3 const at = geometry.triangles[i] + offset;
            return btVector3(at.x, at.y, at.z);
        };
        for(size_t i = 0; i + 2 < geometry.triangles.size(); i += 3)
            built->mesh.addTriangle(pt(i), pt(i + 1), pt(i + 2));
        built->shape     = std::make_unique<btBvhTriangleMeshShape>(&built->mesh, true);
        built->materials = geometry.triangle_materials;
        built->nodes     = geometry.triangle_nodes;
        cached           = built;
        return built;
    }

    std::shared_ptr<slabs_t const> slabs_of(CollisionGeometry::node_t const& node, Vecf3 const& offset)
    {
        auto const key = std::tuple{static_cast<void const*>(node.polygons.data()), offset.x, offset.y, offset.z};
        if(auto cached = m_slabs[key].lock())
            return cached;
        struct face_t
        {
            Vecf3              centre{0.f};
            Vecf3              normal{0.f};
            f32                area{0.f};
            std::vector<Vecf3> points; /* the polygon and its inward copy, corner by corner */
        };
        std::vector<face_t> faces;
        for(auto const& face : node.polygons)
        {
            if(face.size() < 3)
                continue;
            Vecf3 normal{0.f};
            for(size_t i = 0; i < face.size(); i++)
                normal += glm::cross(face[i], face[(i + 1) % face.size()]);
            if(glm::dot(normal, normal) < 1e-12f)
                continue;
            Vecf3 const inward = -glm::normalize(normal) * slab_thickness;
            auto&       f      = faces.emplace_back();
            f.normal           = glm::normalize(normal);
            f.area             = glm::length(normal) / 2.f;
            for(auto const& pt : face)
            {
                f.centre += (pt + offset) / static_cast<f32>(face.size());
                f.points.push_back(pt + offset);
                f.points.push_back(pt + offset + inward);
            }
        }
        auto built    = std::make_shared<slabs_t>();
        bool const both = faces.size() > grown_faces;
        auto add_hull = [&built](auto const& points, piece_t kind) {
            auto hull = std::make_shared<btConvexHullShape>();
            for(auto const& pt : points)
                hull->addPoint(btVector3(pt.x, pt.y, pt.z), false);
            hull->setMargin(hull_margin);
            hull->recalcLocalAabb();
            hull->setUserIndex(static_cast<int>(kind));
            built->push_back(std::move(hull));
        };
        if(both)
            grow_pieces(faces, [&](auto const& points) { add_hull(points, piece_t::grown); });
        auto piece = [&](auto& self, std::span<face_t> part, u32 depth) -> void {
            Vecf3 lo(std::numeric_limits<f32>::max()), hi(std::numeric_limits<f32>::lowest());
            for(auto const& f : part)
                for(auto const& pt : f.points)
                    lo = glm::min(lo, pt), hi = glm::max(hi, pt);
            Vecf3 const extent = hi - lo;
            i32 const   axis   = extent.x >= extent.y && extent.x >= extent.z ? 0 : extent.y >= extent.z ? 1 : 2;
            if(part.size() > 1 && depth < piece_depth && (part.size() > piece_faces || extent[axis] > piece_size))
            {
                auto const mid = part.begin() + static_cast<std::ptrdiff_t>(part.size() / 2);
                std::nth_element(part.begin(), mid, part.end(), [axis](face_t const& a, face_t const& b) {
                    return a.centre[axis] < b.centre[axis];
                });
                self(self, std::span<face_t>(part.begin(), mid), depth + 1);
                self(self, std::span<face_t>(mid, part.end()), depth + 1);
                return;
            }
            std::vector<Vecf3> points;
            for(auto const& f : part)
                points.insert(points.end(), f.points.begin(), f.points.end());
            add_hull(points, both ? piece_t::coarse : piece_t::whole);
        };
        piece(piece, std::span<face_t>(faces), 0);
        m_slabs[key] = built;
        return built;
    }
    static constexpr f32           foot_radius  = .02f; /* wu */
    /* Friction of a biped standing still */
    static constexpr f32 standing_friction    = 1.f;
    /* A vehicle hull's ground contact, as a multiple of its suspension */
    static constexpr f32 hull_contact_stiffness = 10.f;
    /* Up to this mass a blast moves a body fully, a ghost's */
    static constexpr f32 blast_full_mass = 2000.f;
    /* A corpse that stays this near one spot this many frames lies still */
    static constexpr f32 settled_drift  = .05f; /* wu */
    static constexpr u32 settled_frames = 15;
    /* Frames on the ground after which a corpse is still, sliding or not */
    static constexpr u32 corpse_rest_frames      = 180;
    static constexpr f32 corpse_friction         = 1.f;
    static constexpr f32 corpse_rolling_friction = .1f;
    static constexpr f32 corpse_damping          = .3f;
    static constexpr f32 blast_lift     = .45f;   /* added upward to a blast's push on a body */
    /* How fast carried momentum is lost, wu/s^2 */
    static constexpr f32 carried_ground_decel = 12.f;
    static constexpr f32 carried_air_decel    = .5f;
    /* How fast a rider standing on a deck is pulled back to its spot, 1/s */
    static constexpr f32 deck_hold = 10.f;
    static constexpr f32 landed_rise = .1f; /* wu/s, still rising off a deck */
    /* Knocked further than this, it takes a new spot */
    static constexpr f32 deck_reach = .3f; /* wu */
    static constexpr f32 ladder_reach = .05f; /* wu, contact with a ladder */
    static constexpr f32 ladder_push  = .2f;  /* wu/s into it before it climbs */
    static constexpr f32 takeoff_speed = .5f; /* wu/s up past which a grounded body is jumping */
    /* How deep a lagged body may sink into another before it holds back,
     * and how upright a contact is that it stands on instead */
    static constexpr f32 lagged_overlap  = .01f; /* wu */
    static constexpr f32 standing_normal = .7f;
    static constexpr f32 resting_overlap = .1f; /* wu, sunk into what it stands on */
    std::set<u64>        m_passing; /* remote bodies inside another, not pushing */
    std::set<u64>        m_scripted; /* placed by a script, as its riders are */
    std::set<u64>        m_recorded; /* vehicles a recording drives */
    std::set<u64>        m_flyers;   /* bipeds that fly */
    /* Let go this frame, and what of, 0 if nothing in particular */
    std::vector<std::pair<u64, u64>> m_released;
    /* Bodies let go inside another (a rider in its seat): neither touches
     * the other until they are apart */
    std::vector<std::pair<btCollisionObject*, btCollisionObject*>> m_apart;

    /* The objects a body overlaps, not the level */
    std::vector<btCollisionObject*> overlapping(btRigidBody& body)
    {
        struct found_t : btCollisionWorld::ContactResultCallback
        {
            btCollisionObject const*        self{};
            std::vector<btCollisionObject*> out;

            btScalar addSingleResult(
                btManifoldPoint&                cp,
                btCollisionObjectWrapper const* a,
                int,
                int,
                btCollisionObjectWrapper const* b,
                int,
                int) override
            {
                auto* other = const_cast<btCollisionObject*>(
                    a->getCollisionObject() == self ? b->getCollisionObject()
                                                    : a->getCollisionObject());
                if(cp.getDistance() < 0.f && other->getUserPointer() &&
                   std::find(out.begin(), out.end(), other) == out.end())
                    out.push_back(other);
                return 0;
            }
        };
        found_t found;
        found.self                   = &body;
        found.m_collisionFilterGroup = body.getBroadphaseHandle()->m_collisionFilterGroup;
        found.m_collisionFilterMask  = body.getBroadphaseHandle()->m_collisionFilterMask;
        m_world->contactTest(&body, found);
        return found.out;
    }

    /* Released inside something, it leaves it rather than being thrown out */
    void separate_released()
    {
        for(auto const& [id, from] : std::exchange(m_released, {}))
        {
            auto it = m_bodies.find(id);
            if(it == m_bodies.end() || !it->second.world_body)
                continue;
            btRigidBody& body   = *it->second.world_body;
            auto         others = overlapping(body);
            /* Clear of every wall in a hollow cabin it is still shut in */
            if(auto hull = m_bodies.find(from); hull != m_bodies.end() && hull->second.world_body)
                if(btCollisionObject* left = hull->second.world_body.get();
                   left != &body && std::find(others.begin(), others.end(), left) == others.end())
                    others.push_back(left);
            for(auto* other : others)
            {
                body.setIgnoreCollisionCheck(other, true);
                other->setIgnoreCollisionCheck(&body, true);
                m_apart.emplace_back(&body, other);
            }
        }
        std::erase_if(m_apart, [this](auto const& pair) {
            auto [a, b] = pair;
            struct touch_t : btCollisionWorld::ContactResultCallback
            {
                bool hit{false};
                btScalar addSingleResult(
                    btManifoldPoint& cp, btCollisionObjectWrapper const*, int, int,
                    btCollisionObjectWrapper const*, int, int) override
                {
                    hit = hit || cp.getDistance() < 0.f;
                    return 0;
                }
            } touch;
            /* The ignore hides the pair from the test too */
            a->setIgnoreCollisionCheck(b, false);
            m_world->contactPairTest(a, b, touch);
            /* Inside a moving hull (a Pelican's bay) the test can miss it:
             * apart from one only once outside its bounds */
            if(!touch.hit && (!b->isStaticObject() || b->isKinematicObject()) && a->getBroadphaseHandle() &&
               b->getBroadphaseHandle())
            {
                auto const* ha = a->getBroadphaseHandle();
                auto const* hb = b->getBroadphaseHandle();
                touch.hit = TestAabbAgainstAabb2(ha->m_aabbMin, ha->m_aabbMax, hb->m_aabbMin, hb->m_aabbMax);
            }
            a->setIgnoreCollisionCheck(b, touch.hit);
            if(!touch.hit)
                b->setIgnoreCollisionCheck(a, false);
            return !touch.hit;
        });
    }
    /* How far a deck may leap in a frame and still be stood on */
    static constexpr f32 deck_leap = 4.f; /* wu */
    static constexpr f32 impact_speed    = .5f; /* wu/s */
    /* A vehicle coming at a unit faster than this runs it down */
    static constexpr f32 struck_speed    = 1.f; /* wu/s */
    static constexpr u32 struck_cooldown = 60;  /* steps */
    std::map<u64, btVector3>             m_last_at;
    std::map<std::pair<u64, u64>, u32>   m_last_struck;
    static constexpr u32 impact_cooldown = 9;
    static constexpr u32 impact_settle   = 60;
    u32                  m_steps{0};
    struct glide_t
    {
        btTransform from, to;
    };
    std::map<u64, glide_t> m_glides;
    std::map<u64, u32>   m_last_impact;
    std::map<btRigidBody const*, btVector3> m_before_step;
    std::map<btRigidBody const*, btVector3> m_item_from;
    /* This frame's ticks, from start_restricted to step() to apply() */
    std::vector<TickEvent>       m_pending;
    std::vector<Physics::Velocity> m_tick_velocities;    /*!< For this frame's later ticks */
    std::vector<Physics::Velocity> m_pending_velocities; /*!< Handed to the step with m_pending */
    f32                          m_stepped{0.f};
    std::vector<Physics::Impact> m_impacts;
    static constexpr f32 ground_probe_up   = .2f;
    static constexpr f32 ground_probe_down = .15f;
    static constexpr f32 ground_contact_slop = .05f; /* wu */
    static constexpr f32 ground_normal_min   = .5f;  /* cos 60 deg */
    static constexpr f32 steep_wall_up       = .1f;  /* cos 84 deg: steeper is a wall */
    static constexpr f32           halo_gravity = 9.81f / 3.048f;
    static constexpr f32           grab_range   = 40.f;
    static constexpr f32           forge_turn_rate = 1.5707963f; /* 90 degrees a second */
    static constexpr f32           forge_grow_rate = .7f; /* doubles in about a second */
    static constexpr f32           forge_scale_min = .1f;
    static constexpr f32           forge_scale_max = 10.f;
    static constexpr f32           ground_reach = 30.f; /* wu below */
    static constexpr f32           step_seconds = 1.f / 60.f;
    static constexpr u32 steps_per_tick = 60 / TickClock::rate;
    std::map<u64, Physics::Grab>   m_grab_requests;
    std::map<u64, grab_t>          m_grabs;
    bool                           m_reset_holders{false};

    DebugMarkers*              m_markers{nullptr};
    DebugMarkers::strip_slot_t m_probe_slot{};

    /* Event bus for outgoing events (Overlap); wired by alloc_physics */
    PhysicsBus* m_bus{};

    /* Index buffer for the world shape + triangle → collision surface
     * mapping (material lookup on hit) */
    std::vector<i32> m_triangles;
    std::vector<u32> m_tri_surface;

    static constexpr f32 probe_radius = 0.2f;

    i16               m_built_section{-2};
    u32               m_frame{0};
    bool              m_marker_spawned{false};
    std::unique_ptr<TickQueue> m_ticks;
};

template<typename V>
using PhysicsStepManifest = compo::SubsystemManifest<
    empty_list_t,
    type_list_t<PhysicsSystem<V>, PhysicsBus>,
    empty_list_t>;

/* The frame's Bullet steps, on a worker while the frame is drawn. Bus
 * queries (raycasts, ground probes) read the world it steps, so it waits
 * for every PhysicsBus user */
template<typename V>
struct PhysicsStep
    : compo::RestrictedSubsystem<PhysicsStep<V>, PhysicsStepManifest<V>>
{
    using type  = PhysicsStep<V>;
    using Proxy = compo::proxy_of<PhysicsStepManifest<V>>;

    PhysicsStep()
    {
        this->priority = 3070;
    }

    bool parallel_safe() const override
    {
        return true;
    }

    void start_restricted(Proxy& p, compo::time_point const&)
    {
        p.template subsystem<PhysicsSystem<V>>().step();
    }
};

template<typename V>
using PhysicsApplyManifest = compo::SubsystemManifest<
    type_list_t<
        DebugDraw,
        Model,
        ObjectPhysics,
        PhysicsData,
        PlayerCamera,
        const PlayerInfo,
        const NetworkInfo,
        const AnimationPlayback,
        const BipedStatus>,
    type_list_t<PhysicsSystem<V>, DebugMarkers>,
    empty_list_t>;

/* After the frame is drawn: what the steps moved, into the components */
template<typename V>
struct PhysicsApply
    : compo::RestrictedSubsystem<PhysicsApply<V>, PhysicsApplyManifest<V>>
{
    using type  = PhysicsApply<V>;
    using Proxy = compo::proxy_of<PhysicsApplyManifest<V>>;

    PhysicsApply()
    {
        this->priority = 3073;
    }

    void start_restricted(Proxy& p, compo::time_point const&)
    {
        p.template subsystem<PhysicsSystem<V>>().apply(p);
    }
};

void alloc_physics(compo::EntityContainer& container)
{
    ProfContext _;
    auto&       phys_bus = container.register_subsystem_inplace<PhysicsBus>();
    auto&       physics =
        container.register_subsystem_inplace<PhysicsSystem<halo_version>>();
    container.register_subsystem_inplace<PhysicsStep<halo_version>>();
    container.register_subsystem_inplace<PhysicsApply<halo_version>>();
    physics.m_bus   = &phys_bus;
    physics.m_ticks = std::make_unique<TickQueue>(
        container.subsystem_cast<GameEventBus>());
    container.subsystem_cast<GameEventBus>().addEventFunction<WorldRestoreEvent>(
        0, [&physics](GameEvent&, WorldRestoreEvent*) { physics.m_reorder = true; });
    phys_bus.addEventFunction<Physics::BodyCreationU16>(
        0, [&physics](Physics::Event&, Physics::BodyCreationU16* body_create) {
            physics.create_body(*body_create);
        });
    phys_bus.addEventFunction<Physics::BodyCreationPrebuilt>(
        0, [&physics](Physics::Event&, Physics::BodyCreationPrebuilt* body) {
            physics.adopt_body(std::move(*body));
        });
    phys_bus.addEventFunction<Physics::BodyCreationShape>(
        0, [&physics](Physics::Event&, Physics::BodyCreationShape* body) {
            physics.create_body(*body);
        });
    phys_bus.addEventFunction<Physics::BodyRemoval>(
        0, [&physics](Physics::Event&, Physics::BodyRemoval* removal) {
            physics.remove_body(removal->entity_id);
        });
    phys_bus.addEventFunction<Physics::Reset>(
        0, [&physics](Physics::Event&, Physics::Reset*) {
            physics.reset_world();
        });
    phys_bus.addEventFunction<Physics::OpenBounds>(
        0, [&physics](Physics::Event&, Physics::OpenBounds*) {
            physics.open_bounds();
        });
    physics.m_blast_queue = phys_bus.addQueuedEventFunction<Physics::Blast>(
        0, [&physics](Physics::Event&, Physics::Blast* blast) {
            physics.m_blasts.push_back(*blast);
        });
    phys_bus.addEventFunction<Physics::Impulse>(
        0, [&physics](Physics::Event&, Physics::Impulse* impulse) {
            physics.add_impulse(*impulse);
        });
    phys_bus.addEventFunction<Physics::Velocity>(
        0, [&physics](Physics::Event&, Physics::Velocity* velocity) {
            /* One for a later tick of the frame waits for that tick's step */
            if(velocity->tick > 0)
                physics.m_tick_velocities.push_back(*velocity);
            else
                physics.set_linear_velocity(*velocity);
        });
    phys_bus.addEventFunction<Physics::Translate>(
        0, [&physics](Physics::Event&, Physics::Translate* translation) {
            physics.translate(*translation);
        });
    phys_bus.addEventFunction<Physics::GroundProbe>(
        0, [&physics](Physics::Event&, Physics::GroundProbe* probe) {
            physics.probe_ground(*probe);
        });
    phys_bus.addEventFunction<Physics::Raycast>(
        0, [&physics](Physics::Event&, Physics::Raycast* ray) {
            physics.raycast(*ray);
        });
    phys_bus.addEventFunction<Physics::OutOfWorld>(
        0, [&physics](Physics::Event&, Physics::OutOfWorld* query) {
            query->out = physics.out_of_world(query->position);
        });
    phys_bus.addEventFunction<Physics::Drive>(
        0, [&physics](Physics::Event&, Physics::Drive* drive) {
            physics.steer(*drive);
        });
    phys_bus.addEventFunction<Physics::Grab>(
        0, [&physics](Physics::Event&, Physics::Grab* grab) {
            /* A release only matters to a holder that has something */
            if(grab->held || physics.m_grabs.contains(grab->entity_id))
                physics.m_grab_requests[grab->entity_id] = *grab;
        });
    phys_bus.addEventFunction<Physics::ProbeHere>(
        0, [&container, &physics](Physics::Event&, Physics::ProbeHere*) {
            for(auto const& e : container.select<PlayerCamera>())
            {
                auto* info = container.get<PlayerInfo>(e.id());
                if(info->seat_idx != 0)
                    continue;
                auto* camera = container.get<PlayerCamera>(e.id());
                physics.move_probe(camera->camera.position);
                break;
            }
        });
}

#else

#include <coffee/core/debug/formatting.h>

void alloc_physics(compo::EntityContainer& container)
{
    /* The bus stays available so senders (camera movement, teleport, map
     * loading) compile and run unchanged; events just have no consumer. */
    container.register_subsystem_inplace<PhysicsBus>();
    Coffee::cDebug("physics: built without Bullet support, subsystem disabled");
}

#endif
