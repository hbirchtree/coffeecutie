#pragma once

#include "audio/sounds.h"
#include "components.h"
#include "game_events.h"

#include <map>
#include <vector>

/*! Halo 2/3 objects that break: what is left of each one's damage sections,
 * and the responses its tags give as they are spent */
struct BreakageRunner
{
    /*! Something struck `entity`: a shot on `material` of it, or a blast */
    template<typename Proxy>
    void harm(
        Proxy&                     p,
        u64                        entity,
        f32                        amount,
        blam::damage_kind_t const& kind,
        i16                        material,
        bool                       area,
        u64                        shooter)
    {
        auto const* model = p.template get<Model>(entity);
        if(!model || !model->breakage || amount <= 0.f)
            return;
        auto const breakage = model->breakage;
        auto&      left     = m_left.try_emplace(entity, left_t{*breakage}).first->second;
        if(left.destroyed)
            return;
        left.shooter        = shooter;
        auto const* armor   = breakage->armor.get();
        auto const* part    = armor && !area ? armor->part(material) : nullptr;
        f32 const   scale   = armor && armor->table ? armor->table->scale(kind, part ? part->armor : armor->body) : 1.f;
        i16 const   section = part && part->section >= 0 ? part->section : area ? breakage->indirect : i16(0);
        f32 const   share   = amount * scale / breakage->vitality;
        using flags_t       = blam::damage_section_flags_t;
        bool absorbed       = false;
        if(section >= 0 && static_cast<size_t>(section) < breakage->sections.size())
        {
            auto const& struck = breakage->sections[static_cast<size_t>(section)];
            absorbed           = stl_types::any_flag_of(struck.flags, flags_t::absorbs_body_damage);
            left.sections[static_cast<size_t>(section)].left -= share / std::max(struck.share, 1e-3f);
            respond(p, entity, *breakage, left, static_cast<size_t>(section), area);
        }
        if(!absorbed && (left.body -= share) <= 0.f)
            die(p, entity, *breakage, left);
    }

    /*! Responses whose time has come; then what was destroyed goes */
    template<typename Proxy>
    void tick(Proxy& p, f32 dt)
    {
        std::vector<fuse_t> due;
        std::erase_if(m_fuses, [&](fuse_t& fuse) {
            if((fuse.left -= dt) > 0.f)
                return false;
            due.push_back(fuse);
            return true;
        });
        for(auto const& fuse : due)
        {
            auto const* model = p.template get<Model>(fuse.entity);
            auto        it    = m_left.find(fuse.entity);
            if(!model || !model->breakage || it == m_left.end())
                continue;
            auto const breakage = model->breakage;
            fire(p, fuse.entity, *breakage, it->second, breakage->sections[fuse.section].responses[fuse.response]);
        }
        for(auto it = m_left.begin(); it != m_left.end();)
        {
            if(it->second.destroyed)
            {
                u64 const gone = it->first;
                p.remove_entity_if([gone](compo::Entity const& en) { return en.id == gone; });
            }
            it = it->second.destroyed || !p.template get<Model>(it->first) ? m_left.erase(it) : std::next(it);
        }
    }

    void clear()
    {
        m_left.clear();
        m_fuses.clear();
    }

  private:
    struct left_t
    {
        struct section_t
        {
            f32               left{1.f};
            std::vector<bool> fired;
        };

        explicit left_t(blam::breakage_t const& breakage)
        {
            for(auto const& section : breakage.sections)
                sections.push_back({.fired = std::vector<bool>(section.responses.size())});
        }

        f32                    body{1.f};
        std::vector<section_t> sections;
        u64                    shooter{0}; /*!< Whoever struck it last */
        bool                   dead{false};
        bool                   destroyed{false};
    };

    /* A response waiting out its delay */
    struct fuse_t
    {
        u64    entity{0};
        size_t section{0};
        size_t response{0};
        f32    left{0.f};
    };

    template<typename Proxy>
    void respond(Proxy& p, u64 entity, blam::breakage_t const& breakage, left_t& left, size_t index, bool area)
    {
        using to_t    = blam::damage_response_type_t;
        auto& section = left.sections[index];
        for(size_t i = 0; i < section.fired.size(); i++)
        {
            auto const& response = breakage.sections[index].responses[i];
            if(section.fired[i] || std::max(section.left, 0.f) > response.threshold ||
               (response.to == to_t::area && !area) || (response.to == to_t::local && area))
                continue;
            section.fired[i] = true;
            if(response.delay <= 0.f)
            {
                fire(p, entity, breakage, left, response);
                continue;
            }
            m_fuses.push_back({entity, index, i, response.delay});
            if(auto const at = middle(p, entity))
                for(auto const& effect : response.waiting)
                    play(p, *at, effect);
        }
    }

    template<typename Proxy>
    void fire(Proxy& p, u64 entity, blam::breakage_t const& breakage, left_t& left, blam::breakage_t::response_t const& response)
    {
        using flags_t = blam::damage_response_flags_t;
        if(auto const at = middle(p, entity); at && !left.destroyed)
        {
            for(auto const& effect : response.effects)
                play(p, *at, effect);
            if(auto const& blast = response.blast)
            {
                GameEvent       ev{.type = GameEvent::AreaDamage};
                AreaDamageEvent area{
                    .position = *at,
                    .shooter  = left.shooter,
                    .amount   = (blast->damage.x + blast->damage.y) * .5f,
                    .radius   = blast->radius,
                    .push     = blast->push,
                    .kind     = blast->kind,
                };
                p.template subsystem<GameEventBus>().inject(ev, &area);
            }
        }
        if(stl_types::any_flag_of(response.flags, flags_t::kills_object))
            die(p, entity, breakage, left);
        if(stl_types::any_flag_of(response.flags, flags_t::destroys_object) && !left.destroyed)
        {
            spend(p, entity, breakage, left, blam::damage_section_flags_t::takes_full_damage_when_destroyed);
            left.destroyed = true;
        }
    }

    template<typename Proxy>
    void die(Proxy& p, u64 entity, blam::breakage_t const& breakage, left_t& left)
    {
        if(std::exchange(left.dead, true))
            return;
        spend(p, entity, breakage, left, blam::damage_section_flags_t::takes_full_damage_when_dead);
    }

    /* Every section marked so is spent at once */
    template<typename Proxy>
    void spend(Proxy& p, u64 entity, blam::breakage_t const& breakage, left_t& left, blam::damage_section_flags_t when)
    {
        for(size_t i = 0; i < breakage.sections.size(); i++)
            if(stl_types::any_flag_of(breakage.sections[i].flags, when))
            {
                left.sections[i].left = 0.f;
                respond(p, entity, breakage, left, i, false);
            }
    }

    template<typename Proxy>
    static std::optional<Vecf3> middle(Proxy& p, u64 entity)
    {
        auto const* model = p.template get<Model>(entity);
        if(!model)
            return std::nullopt;
        auto const* physics = p.template get<ObjectPhysics>(entity);
        return model->position + model->rotation * (physics ? physics->center_of_mass : Vecf3(0.f));
    }

    template<typename Proxy>
    static void play(Proxy& p, Vecf3 const& at, blam::breakage_t::effect_t const& effect)
    {
        GameEvent         ev{.type = GameEvent::ImpactEffect};
        ImpactEffectEvent shown{
            .effect   = {static_cast<MapGameEvent::game_t>(effect.game), effect.tag},
            .position = at,
        };
        p.template subsystem<GameEventBus>().inject(ev, &shown);
        auto* bus = p.template service<comp_app::EventBus<SoundEvent>>();
        for(u32 const sound : effect.sounds)
        {
            SoundEvent     heard{.type = SoundEvent::play_sound};
            PlaySoundEvent sounds{
                .external = ExternalSound{static_cast<MapGameEvent::game_t>(effect.game), sound}.key(),
                .position = at,
            };
            if(bus)
                bus->inject(heard, &sounds);
        }
    }

    std::map<u64, left_t> m_left;
    std::vector<fuse_t>   m_fuses;
};
