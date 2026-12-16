#pragma once

#include "components.h"

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <random>
#include <vector>

/* A wasp that takes an interest in a player who stands still too long: it
 * circles their ears until they walk off, swat it or bore it. Only seen and
 * heard on the machine it bothers */
struct wasp_t
{
    enum phase_t
    {
        away,
        circling,
        leaving,
        swatted,
    } phase{away};

    Vecf3 at{};
    Vecf3 velocity{};
    f32   roll{0.f};
    f32   size{.035f}; /*!< wu across, some way over life size */

    static constexpr f32 patience  = 45.f;  /* s a player stands before it comes */
    static constexpr f32 interest  = 30.f;  /* s it stays */
    static constexpr f32 rest      = 240.f; /* s until it may come back */
    static constexpr f32 stands    = .3f;   /* wu a player may shift and still be standing */
    static constexpr f32 outrun    = 3.f;   /* wu from where it found them that shakes it off */
    static constexpr f32 swat_reach = .8f;  /* wu */

    bool visible() const
    {
        return phase != away;
    }
    bool buzzes() const
    {
        return phase == circling || phase == leaving;
    }

    /* `eye`, `right` and `up` are the player's view; not `bothered` while
     * riding, in a cutscene and the like */
    void update(f32 dt, Vecf3 const& eye, Vecf3 const& right, Vecf3 const& up, bool bothered)
    {
        m_age += dt;
        m_rest = std::max(m_rest - dt, 0.f);
        if(!bothered || glm::distance(eye, m_stood) > (phase == circling ? outrun : stands))
        {
            m_stood = eye;
            m_still = 0.f;
            if(phase == circling)
                leave();
        }
        m_still += dt;
        Vecf3 const ahead = glm::cross(up, right);
        switch(phase)
        {
        case away:
            if(m_still < patience || m_rest > 0.f)
                return;
            go(circling);
            at       = eye + ahead * 4.f + up * 1.5f;
            velocity = {};
            break;
        case circling: {
            if(m_age > interest)
                return leave();
            /* At one ear for a while, then past the face to the other */
            if((m_turn -= dt) <= 0.f)
            {
                m_side = -m_side;
                m_turn = std::uniform_real_distribution<f32>(1.5f, 4.f)(m_random);
            }
            f32 const   t = m_age;
            Vecf3 const target =
                eye + right * (m_side * (.2f + .06f * std::sin(t * 5.3f))) +
                ahead * (.22f + .1f * std::sin(t * 3.1f)) + up * (.03f + .07f * std::sin(t * 7.7f) + .02f * std::sin(t * 23.f));
            Vecf3 const before = at;
            at += (target - at) * std::min(dt * 5.f, 1.f);
            if(dt > 0.f)
                velocity = (at - before) / dt;
            roll = std::sin(t * 9.f) * .35f;
            break;
        }
        case leaving:
            velocity += (up * 2.5f + m_exit * 2.f) * dt;
            at += velocity * dt;
            if(m_age > 4.f)
                go(away);
            break;
        case swatted:
            velocity.z -= 6.f * dt;
            at += velocity * dt;
            roll += dt * 18.f;
            if(m_age > 1.5f)
                go(away);
            break;
        }
    }

    /* A melee by the player it circles, aimed `forward` */
    bool swat(Vecf3 const& eye, Vecf3 const& forward)
    {
        if(phase != circling || glm::distance(eye, at) > swat_reach || glm::dot(at - eye, forward) < 0.f)
            return false;
        go(swatted);
        velocity = forward * 1.5f + Vecf3{0.f, 0.f, .8f};
        return true;
    }

    void leave()
    {
        m_exit = glm::length(velocity) > 1e-3f ? glm::normalize(velocity) : Vecf3{1.f, 0.f, 0.f};
        go(leaving);
    }

    static constexpr u32 picture_size = 32;

    /* RGBA, seen from the side, wings up or down */
    static std::vector<u8> picture(bool wings_up, bool facing_left)
    {
        std::vector<u8> out(picture_size * picture_size * 4);
        auto const      within = [](f32 x, f32 y, f32 cx, f32 cy, f32 rx, f32 ry, f32 turn) {
            f32 const dx = x - cx, dy = y - cy, c = std::cos(turn), s = std::sin(turn);
            f32 const u = (dx * c + dy * s) / rx, v = (dy * c - dx * s) / ry;
            return u * u + v * v < 1.f;
        };
        for(u32 py = 0; py < picture_size; py++)
            for(u32 px = 0; px < picture_size; px++)
            {
                f32 const x = ((static_cast<f32>(px) + .5f) / picture_size * 2.f - 1.f) * (facing_left ? -1.f : 1.f);
                f32 const y = 1.f - (static_cast<f32>(py) + .5f) / picture_size * 2.f;
                std::array<u8, 4> color{0, 0, 0, 0};
                f32 const         lift = wings_up ? 1.f : -.25f;
                if(within(x, y, -.02f, .1f + .38f * lift, .16f, .42f, .35f * lift) ||
                   within(x, y, .22f, .1f + .34f * lift, .13f, .36f, -.3f * lift))
                    color = {225, 235, 245, 130};
                bool const tail = within(x, y, -.42f, -.12f, .42f, .2f, .25f);
                if(tail)
                    color = static_cast<int>((x + 1.f) * 7.f) % 2 ? std::array<u8, 4>{250, 200, 20, 255}
                                                                   : std::array<u8, 4>{20, 16, 10, 255};
                else if(x < -.78f && x > -.97f && std::abs(y + .24f) < (x + .97f) * .3f)
                    color = {20, 16, 10, 255}; /* sting */
                if(within(x, y, .16f, 0.f, .24f, .2f, 0.f))
                    color = {45, 32, 12, 255};
                if(within(x, y, .55f, .02f, .2f, .18f, 0.f))
                    color = {240, 185, 25, 255};
                if(within(x, y, .62f, .07f, .09f, .1f, 0.f))
                    color = {10, 8, 6, 255};
                std::copy(color.begin(), color.end(), out.begin() + (py * picture_size + px) * 4);
            }
        return out;
    }

    static constexpr u32 buzz_rate = 22050;

    /* One second that loops: every part of it a whole number of hertz */
    static std::vector<i16> buzz()
    {
        std::vector<i16> out(buzz_rate);
        for(u32 i = 0; i < buzz_rate; i++)
        {
            f32 const t     = static_cast<f32>(i) / buzz_rate * glm::two_pi<f32>();
            f32       value = 0.f;
            for(u32 harmonic = 1; harmonic <= 14; harmonic++)
                value += std::sin(t * 190.f * static_cast<f32>(harmonic) + .6f * std::sin(t * 11.f)) /
                         std::pow(static_cast<f32>(harmonic), .8f);
            f32 const flutter = .8f + .12f * std::sin(t * 17.f) + .08f * std::sin(t * 5.f);
            out[i]            = static_cast<i16>(std::clamp(value * flutter * .22f, -1.f, 1.f) * 32000.f);
        }
        return out;
    }

  private:
    void go(phase_t next)
    {
        if(next == away)
            m_rest = rest;
        phase = next;
        m_age = 0.f;
    }

    Vecf3            m_stood{};
    Vecf3            m_exit{};
    f32              m_still{0.f};
    f32              m_age{0.f};
    f32              m_rest{0.f};
    f32              m_turn{0.f};
    f32              m_side{1.f};
    std::minstd_rand m_random{486};
};
