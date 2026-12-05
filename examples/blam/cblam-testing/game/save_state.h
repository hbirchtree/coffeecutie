#pragma once

#include <coffee/components/entity_container.h>
#include <coffee/components/subsystem.h>
#include <peripherals/typing/vectors/glm_vector_types.h>

#include <nlohmann/json.hpp>

#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

/* A checkpoint value as JSON, for a checkpoint kept on disk. A value is read
 * into the live one it goes back to, so what has no `save_read` of its own
 * (a tag pointer) stays as it is */
template<typename T>
requires std::is_arithmetic_v<T>
void save_write(nlohmann::json& j, T const& v)
{
    j = v;
}
template<typename T>
requires std::is_arithmetic_v<T>
void save_read(nlohmann::json const& j, T& v)
{
    v = j.get<T>();
}
template<typename T>
requires std::is_enum_v<T>
void save_write(nlohmann::json& j, T const& v)
{
    j = static_cast<std::underlying_type_t<T>>(v);
}
template<typename T>
requires std::is_enum_v<T>
void save_read(nlohmann::json const& j, T& v)
{
    v = static_cast<T>(j.get<std::underlying_type_t<T>>());
}
inline void save_write(nlohmann::json& j, typing::vector_types::Vecf3 const& v)
{
    j = {v.x, v.y, v.z};
}
inline void save_read(nlohmann::json const& j, typing::vector_types::Vecf3& v)
{
    v = {j.at(0).get<float>(), j.at(1).get<float>(), j.at(2).get<float>()};
}
inline void save_write(nlohmann::json& j, typing::vector_types::Quatf const& v)
{
    j = {v.w, v.x, v.y, v.z};
}
inline void save_read(nlohmann::json const& j, typing::vector_types::Quatf& v)
{
    v = typing::vector_types::Quatf(
        j.at(0).get<float>(), j.at(1).get<float>(), j.at(2).get<float>(), j.at(3).get<float>());
}
template<typename T, size_t N>
void save_write(nlohmann::json& j, std::array<T, N> const& v)
{
    j = nlohmann::json::array();
    for(auto const& x : v)
        save_write(j.emplace_back(), x);
}
template<typename T, size_t N>
void save_read(nlohmann::json const& j, std::array<T, N>& v)
{
    for(size_t i = 0; i < N && i < j.size(); i++)
        save_read(j.at(i), v[i]);
}
template<typename T>
void save_write(nlohmann::json& j, std::optional<T> const& v)
{
    if(v)
        save_write(j, *v);
    else
        j = nullptr;
}
template<typename T>
void save_read(nlohmann::json const& j, std::optional<T>& v)
{
    if(j.is_null())
        return v.reset();
    T value = v.value_or(T{});
    save_read(j, value);
    v = value;
}

template<typename T>
concept save_persistable = requires(nlohmann::json& j, nlohmann::json const& cj, T& v, T const& cv) {
    save_write(j, cv);
    save_read(cj, v);
};

/* What a checkpoint keeps, bound once by the systems that own it, and taken
 * or put back at the end of the frame a WorldSave or WorldRestore was raised,
 * when the container is quiet. Only the authority saves.
 *
 * Entities are the networked objects, matched by net id, and with
 * `players` the players, by index; where players stand and what they hold
 * is the CheckpointSystem's. Going back:
 *  - an object saved and still there gets its values back;
 *  - one saved and gone since gets them once it is spawned again with the
 *    component (or `create` gives it one), if within `pending_frames`;
 *  - one made since is left alone: CheckpointSystem despawns it.
 * Entity ids held in a bound value are carried across by net id with
 * `entity`, and become 0 when what they named is gone.
 *
 * A subsystem's own state, such as the effects' decals, is copied whole
 * with an object binding; whatever else it made since, and that may simply
 * go, is for an `on_restore` to clear */
struct SaveState : compo::SubsystemBase
{
    using type = SaveState;
    using u32  = libc_types::u32;
    using u64  = libc_types::u64;
    using key_t = u64; /*!< A net id, or a player's index above them */

    static constexpr key_t player_key(u32 index)
    {
        return (key_t(1) << 32) | index;
    }

    static constexpr bool is_player(key_t key)
    {
        return (key >> 32) != 0;
    }

    /* Saved entity ids to live ones */
    struct remap_t
    {
        compo::EntityContainer const* container{nullptr};
        std::map<u64, key_t> const*   saved_keys{nullptr}; /* entity at the save, its key */
        std::map<key_t, u64> const*   live{nullptr};       /* key, entity now */

        u64 operator()(u64 id) const;
    };

    struct entity_binding_base
    {
        virtual ~entity_binding_base() = default;
        virtual void take(compo::EntityContainer& e, std::map<u64, key_t> const& entities) = 0;
        /* False while the entity can't take it yet */
        virtual bool put(compo::EntityContainer& e, u64 id, key_t key, remap_t const& remap) = 0;
        virtual void keys(std::vector<key_t>& out) const = 0;
        /* On disk, by key; null where its value can't be written */
        virtual nlohmann::json write() const                 = 0;
        virtual void           read(nlohmann::json const& j) = 0;
    };

    /* A component, or one member of it */
    template<typename C, typename V>
    struct entity_binding : entity_binding_base
    {
        using value_type = typename C::value_type;
        using access_t   = std::function<V&(value_type&)>;
        using after_t    = std::function<void(compo::EntityContainer&, u64, value_type&)>;

        explicit entity_binding(access_t access)
            : m_access(std::move(access))
        {
        }

        /* A member holding an entity id; whole components only */
        entity_binding& entity(u64 value_type::*member)
        {
            static_assert(std::is_same_v<V, value_type>);
            m_entities.push_back(member);
            return *this;
        }

        /* Run on each entity once its value is back */
        entity_binding& then(after_t after)
        {
            m_after.push_back(std::move(after));
            return *this;
        }

        /* An object spawned again without the component gets one */
        entity_binding& create()
        {
            m_create = true;
            return *this;
        }

        /* Players' too */
        entity_binding& players()
        {
            m_players = true;
            return *this;
        }

        void take(compo::EntityContainer& e, std::map<u64, key_t> const& entities) override
        {
            m_saved.clear();
            m_loaded.clear();
            for(auto const& [id, key] : entities)
                if(auto* c = e.get<C>(id); c && (m_players || !is_player(key)))
                    m_saved.emplace(key, m_access(*c));
        }

        bool put(compo::EntityContainer& e, u64 id, key_t key, remap_t const& remap) override
        {
            auto it     = m_saved.find(key);
            auto loaded = m_loaded.find(key);
            if(it == m_saved.end() && loaded == m_loaded.end())
                return true;
            auto* c = e.get<C>(id);
            if(!c && m_create)
            {
                e.add_component<C>(id);
                c = e.get<C>(id);
            }
            if(!c)
                return false;
            if(it != m_saved.end())
                m_access(*c) = it->second;
            else if constexpr(save_persistable<V>)
                save_read(loaded->second, m_access(*c));
            if constexpr(std::is_same_v<V, value_type>)
                for(auto member : m_entities)
                    (*c).*member = remap((*c).*member);
            for(auto const& after : m_after)
                after(e, id, *c);
            return true;
        }

        void keys(std::vector<key_t>& out) const override
        {
            for(auto const& [key, _] : m_saved)
                out.push_back(key);
            for(auto const& [key, _] : m_loaded)
                out.push_back(key);
        }

        nlohmann::json write() const override
        {
            if constexpr(save_persistable<V>)
            {
                nlohmann::json out = nlohmann::json::object();
                for(auto const& [key, value] : m_saved)
                    save_write(out[std::to_string(key)], value);
                return out;
            } else
                return nullptr;
        }

        void read(nlohmann::json const& j) override
        {
            m_saved.clear();
            m_loaded.clear();
            if(!j.is_object())
                return;
            for(auto const& [key, value] : j.items())
                m_loaded[std::stoull(key)] = value;
        }

      private:
        std::map<key_t, nlohmann::json>  m_loaded; /*!< From disk, read into the live value */
        access_t                         m_access;
        std::vector<u64 value_type::*>   m_entities;
        std::vector<after_t>             m_after;
        bool                             m_create{false};
        bool                             m_players{false};
        std::map<key_t, V>               m_saved;
    };

    struct object_binding_base
    {
        virtual ~object_binding_base() = default;
        virtual void take()            = 0;
        virtual void put()             = 0;
    };

    /* A checkpoint on disk: each owner of saved state writes its own part,
     * and reads it back into what its next restore puts back */
    using writer_t = std::function<nlohmann::json(compo::EntityContainer&)>;
    using reader_t = std::function<void(compo::EntityContainer&, nlohmann::json const&)>;
    void persist(std::string name, writer_t write, reader_t read)
    {
        m_parts.push_back({std::move(name), std::move(write), std::move(read)});
    }

    nlohmann::json write(compo::EntityContainer& e) const;
    /* Where F5 keeps its checkpoint: beside config.json */
    static std::string checkpoint_path();
    /* Saves the world and writes it out once every owner has its copy */
    void save_file(std::string path)
    {
        m_write_path = std::move(path);
    }
    /* Read once the map is loaded and `after` frames on, then gone back to */
    static constexpr u32 play_wait_frames = 600;
    /* With a map named, it waits for that map to be the one loaded */
    void load_file(std::string path, u32 after = 0, std::optional<std::string> map = {})
    {
        m_read_path  = std::move(path);
        m_read_map   = std::move(map);
        /* A save already asked for is taken first, not over what is read */
        m_read_after = std::max(after, 3u);
        m_play_wait  = 0;
    }
    /* One is on its way out to disk */
    bool writing() const
    {
        return m_write_path.has_value();
    }
    /* One is on its way in: a save now would replace it */
    bool loading() const
    {
        return m_read_path || m_release_wait > 0;
    }
    /* Then a WorldRestore puts it back */
    void read(compo::EntityContainer& e, nlohmann::json const& j, u32 generation);

    template<typename O, typename M>
    struct object_binding : object_binding_base
    {
        object_binding(O& owner, M O::*member)
            : m_owner(owner)
            , m_member(member)
        {
        }

        void take() override
        {
            m_saved = m_owner.*m_member;
        }

        void put() override
        {
            m_owner.*m_member = m_saved;
        }

      private:
        O&    m_owner;
        M O::*m_member;
        M     m_saved{};
    };

    /* A whole component; it must be safe to copy */
    template<typename C>
    entity_binding<C, typename C::value_type>& bind(compo::EntityContainer&)
    {
        using T = typename C::value_type;
        static_assert(std::is_copy_assignable_v<T>, "bind members of components that can't be copied");
        auto binding = std::make_unique<entity_binding<C, T>>([](T& c) -> T& { return c; });
        auto& out    = *binding;
        m_entities.push_back(std::move(binding));
        return out;
    }

    /* One member of a component */
    template<typename C, typename M>
    entity_binding<C, M>& bind(compo::EntityContainer&, M C::*member)
    {
        static_assert(std::is_copy_assignable_v<M>);
        static_assert(std::is_same_v<typename C::value_type, C>);
        auto binding = std::make_unique<entity_binding<C, M>>([member](C& c) -> M& { return c.*member; });
        auto& out    = *binding;
        m_entities.push_back(std::move(binding));
        return out;
    }

    /* A member of a subsystem or another long-lived object */
    template<typename O, typename M>
    void bind(O& owner, M O::*member)
    {
        static_assert(std::is_copy_assignable_v<M>);
        m_objects.push_back(std::make_unique<object_binding<O, M>>(owner, member));
    }

    /* State that just goes on a restore */
    void on_restore(std::function<void(compo::EntityContainer&)> reset)
    {
        m_resets.push_back(std::move(reset));
    }

    void take(compo::EntityContainer& e, u32 generation);
    void put(compo::EntityContainer& e, u32 generation);
    void settle(compo::EntityContainer& e);

    /* Frames after a map loads before a checkpoint from disk goes in: the
     * scenario's start has run, its player not yet fallen far */
    static constexpr u32 file_settle_frames = 5;
    /* And then until a plug may go on from it */
    static constexpr u32 release_frames = 60;

    /* How many frames a saved object may take to be spawned again */
    static constexpr u32 pending_frames = 300;

  private:
    std::map<key_t, u64> live_entities(compo::EntityContainer& e) const;

    std::vector<std::unique_ptr<entity_binding_base>> m_entities;
    std::vector<std::unique_ptr<object_binding_base>> m_objects;
    std::vector<std::function<void(compo::EntityContainer&)>> m_resets;
    struct part_t
    {
        std::string name;
        writer_t    write;
        reader_t    read;
    };
    std::vector<part_t> m_parts;
    std::optional<std::string> m_write_path, m_read_path, m_read_map;
    u32                        m_write_wait{0}, m_read_after{0};
    u32                        m_play_wait{0}; /*!< Frames a load waited for our players to be in play */
    u32                        m_release_wait{0}; /*!< Frames until a plug's "checkpoint" sync goes */

    friend SaveState& alloc_save_state(compo::EntityContainer& e);

    bool               m_saved{false};
    u32                m_generation{0};
    std::map<u64, key_t> m_saved_keys; /*!< Entity at the save, its key */
    /*! Binding and key still to put back, frames left */
    std::map<std::pair<size_t, key_t>, u32> m_pending;
};

/* Registers the save state; before the systems that bind into it */
SaveState& alloc_save_state(compo::EntityContainer& e);
