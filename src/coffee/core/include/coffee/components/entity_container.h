#pragma once

#include <algorithm>
#include <array>
#include <unordered_map>

#include <coffee/components/scheduling.h>
#include <coffee/components/types.h>
#include <coffee/components/worker_pool.h>
#include <coffee/core/printing/log_interface.h>
#include <peripherals/stl/non_copy.h>
#include <peripherals/stl/quick_container.h>

#include <platforms/stacktrace.h>

namespace compo {
namespace convenience {

using hash_type = declmemtype(&std::type_info::hash_code);

template<typename T>
FORCEDINLINE hash_type type_hash_v()
{
    /* Hashes the type's name, on some platforms on every call */
    static hash_type const hash = typeid(T).hash_code();
    return hash;
}

/*! For what was registered as a T, so there is nothing to check */
template<typename T, typename Base>
FORCEDINLINE T* registered_cast(Base* base)
{
    if constexpr(requires { static_cast<T*>(base); })
        return static_cast<T*>(base);
    else
        return dynamic_cast<T*>(base);
}

} // namespace convenience

using convenience::type_hash_v;
using stl_types::quick_container;

namespace detail {
struct visitor_path;
}

template<typename ContainerType>
struct EntityRef;

template<typename ContainerType, typename ComponentType>
struct ComponentRef;

template<typename AccessList, typename... Components>
struct ComponentEntityRef;

template<typename AccessList, typename... Components>
struct component_query;

template<typename ProxyType>
struct proxy_entity_query;

template<typename Service>
struct ServiceRef;

template<typename T, bool Reversed = false>
struct service_query;

struct reverse_query_t
{
};

constexpr reverse_query_t reverse_query;

namespace matchers {

template<typename subsystem_list>
struct all_subsystems_in
{
    struct match_single
    {
        match_single(SubsystemBase* sub, bool& match)
            : sub(sub)
            , match(match)
        {
        }

        template<typename T>
        void operator()()
        {
            match = match || C_DCAST<T>(sub);
        }

        SubsystemBase* sub;
        bool&          match;
    };

    static bool match(SubsystemBase* sub)
    {
        bool out = false;
        type_safety::type_list::for_each<subsystem_list>(
            match_single(sub, out));
        return out;
    }
};

} // namespace matchers

template<class T>
concept is_matcher =
    std::is_same_v<decltype(T::match(std::declval<SubsystemBase>())), bool>;

template<typename BaseType>
using service_sort_predicate = std::function<bool(BaseType*, BaseType*)>;

template<class T>
concept has_priority =
    requires(T& a) { std::is_integral_v<decltype(a.priority)>; };

namespace sorter {

template<class BaseType, class CompType>
requires has_priority<CompType>
constexpr bool (*priority_ranked)(BaseType*, BaseType*) =
    [](BaseType* left, BaseType* right) {
        return dynamic_cast<CompType*>(left)->priority <
               dynamic_cast<CompType*>(right)->priority;
    };

} // namespace sorter

struct EntityContainer : stl_types::non_copy
{
    enum DebugFlags
    {
        Verbose_Subsystems = 0x1,
        Verbose_Visitors   = 0x2,
        Verbose_Schedule   = 0x4,
    };

    friend struct Entity;
    template<typename T, bool Reversed>
    friend struct service_query;

    EntityContainer()
        : entity_counter(0)
        , debug_flags(0)
    {
        time_offset = clock::now() - clock::time_point();
    }

    struct entity_query
    {
        using value_type       = EntityRef<EntityContainer>;
        using size_type        = szptr;
        using entity_predicate = std::function<bool(Entity const&)>;

        /* Tag mode: the mask is tested inline in operator++, no
         * type-erased predicate call per entity */
        entity_query(EntityContainer& c, u64 tags)
            : m_container(&c)
            , m_tags(tags)
            , m_tag_mode(true)
        {
            it = std::find_if(
                m_container->entities.begin(),
                m_container->entities.end(),
                [tags](Entity const& e) { return (e.tags & tags) == tags; });
        }

        entity_query(EntityContainer& c, entity_predicate&& predicate)
            : pred(std::move(predicate))
            , m_container(&c)
        {
            initialize_iterator();
        }

        entity_query(EntityContainer& c)
            : m_container(&c)
            , it(m_container->entities.end())
        {
        }

        entity_query& operator++()
        {
            if(m_tag_mode)
            {
                auto end = m_container->entities.end();
                ++it;
                while(it != end && (it->tags & m_tags) != m_tags)
                    ++it;
            } else
                it = std::find_if(++it, m_container->entities.end(), pred);
            return *this;
        }

        bool operator==(entity_query const& other) const
        {
            return it == other.it;
        }

        /* Returns a lightweight EntityRef into the container; defined
         * out-of-line in entity_reference.h where EntityRef is complete */
        EntityRef<EntityContainer> operator*() const;

      private:
        void initialize_iterator()
        {
            it = std::find_if(
                m_container->entities.begin(),
                m_container->entities.end(),
                pred);
        }

        entity_predicate const        pred;
        EntityContainer* const        m_container;
        std::vector<Entity>::iterator it;
        u64                           m_tags{0};
        bool                          m_tag_mode{false};
    };

    /*
     *
     * Lifetime events
     *
     */

    void exec();

    void reset()
    {
        entity_counter = 0;

        entities.clear();
        subsystems.clear();
        components.clear();
        component_slots = {};
    }

    /*!
     * \brief Used to hint to the entity container and components
     *  to increase their buffer sizes.
     * This avoids stalling on resizing vectors.
     *
     * \param recipe Type of entity to preallocate, will affect components
     * \param count How much to expand, calling prealloc() multiple
     *               times will not stack.
     */
    void prealloc(EntityRecipe const& recipe, szptr count)
    {
        entities.reserve(entities.size() + count);

        for(auto type_id : recipe.components)
            container(type_id).prealloc(count);
    }

    /*
     *
     * Creation and registering components and entities
     *
     */

    template<typename ComponentType>
    void register_component(
        std::unique_ptr<ComponentContainer<ComponentType>>&& c);

    template<typename ContainerType, typename... Args>
    void register_component_inplace(Args... args)
    {
        register_component<ContainerType>(
            std::make_unique<typename ContainerType::type>(
                std::forward<Args>(args)...));
    }

    template<typename OutputType>
    void register_subsystem(std::unique_ptr<typename OutputType::type>&& sys)
    {
        const type_hash type_id = type_hash_v<OutputType>();

        if(subsystems.find(type_id) != subsystems.end())
            throw implementation_error(
                "cannot register subsystem twice: " +
                platform::stacktrace::demangle::type_name<OutputType>());

        subsystems.emplace(type_id, std::move(sys));
    }

    void register_system(std::unique_ptr<EntityVisitorBase>&& visitor)
    {
        visitors.push_back(std::move(visitor));
    }

    template<
        typename OutputType,
        typename AllocType = typename OutputType::type,
        typename... Args>
    requires std::is_convertible_v<AllocType*, typename OutputType::type*>
    AllocType& register_subsystem_inplace(Args... args)
    {
        register_subsystem<OutputType>(
            std::make_unique<AllocType>(std::forward<Args>(args)...));

        return C_OCAST<AllocType&>(subsystem_cast<OutputType>());
    }

    template<typename SystemType, typename... Args>
    void register_inplace(Args... args)
    {
        register_system(
            std::make_unique<SystemType>(std::forward<Args>(args)...));
    }

    template<typename ServiceType, typename SubsystemType>
    void register_subsystem_services(SubsystemType* subsystem);

    inline void add_component(u64 entity_id, size_t type_id)
    {
        container(type_id).register_entity(entity_id);
    }

    template<typename T>
    inline void add_component(u64 entity_id)
    {
        add_component(entity_id, type_hash_v<T>());
    }

    /*
     *
     * For querying components or getting data
     *
     */

    quick_container<entity_query> select(u64 tags)
    {
        return quick_container<entity_query>(
            entity_query(*this, tags), entity_query(*this));
    }

    /*!
     * \brief Iterate entities carrying all of the given components.
     *
     * Walks the first component's dense id list and filters on the rest
     * with O(1) sparse-set membership tests, so put the rarest component
     * first. The yielded ComponentEntityRef carries direct payload
     * pointers for every listed component: ref.get<T>() for a listed T is
     * a plain dereference, no per-entity lookup.
     */
    template<is_component_tag... Components>
    requires(sizeof...(Components) >= 1)
    quick_container<component_query<void, Components...>> select()
    {
        return select_restricted<void, Components...>();
    }

    template<typename AccessList, is_component_tag... Components>
    requires(sizeof...(Components) >= 1)
    quick_container<component_query<AccessList, Components...>>
    select_restricted()
    {
        return quick_container<component_query<AccessList, Components...>>(
            component_query<AccessList, Components...>(*this, false),
            component_query<AccessList, Components...>(*this, true));
    }

    template<is_matcher Matcher>
    quick_container<entity_query> match()
    {
        return quick_container<entity_query>(
            entity_query(
                *this,
                [this](Entity const& e) {
                    return Matcher::match(*this, e.id);
                }),
            entity_query(*this));
    }

    ComponentContainerBase& container(size_t type_id)
    {
        auto it = components.find(type_id);

        if(it == components.end())
            throw undefined_behavior("component not found");

        return *it->second;
    }

    template<is_component_tag ComponentType>
    typename ComponentType::type& container_cast()
    {
        const type_hash type_id = type_hash_v<ComponentType>();

        auto it = components.find(type_id);

        if(it == components.end())
            ThrowNotFound<ComponentType>("component not found: ");

        auto ptr = C_DCAST<typename ComponentType::type>(it->second.get());

        if(ptr)
            return *ptr;
        else
            ThrowNotFound<ComponentType>("component not found: ");
    }

    template<is_component_tag ComponentType>
    ComponentContainer<ComponentType>& container()
    {
        using container_t = ComponentContainer<ComponentType>;

        const type_hash type_id = type_hash_v<ComponentType>();

        auto const& near = component_slot(type_id);
        if(near.container && near.type == type_id)
            return *convenience::registered_cast<container_t>(near.container);

        auto it = components.find(type_id);

        if(it == components.end())
            ThrowNotFound<ComponentType>("component not found: ");

        return *convenience::registered_cast<container_t>(it->second.get());
    }

    template<is_subsystem SubsystemType>
    typename SubsystemType::type& subsystem_cast()
    {
        const type_hash type_id = type_hash_v<SubsystemType>();

        auto it = subsystems.find(type_id);

        if(it == subsystems.end())
            ThrowNotFound<SubsystemType>("subsystem not found: ");

        auto ptr = convenience::registered_cast<typename SubsystemType::type>(
            it->second.get());

        if(ptr)
            return *ptr;
        else
            ThrowNotFound<SubsystemType>("subsystem not found: ");
    }

    template<is_tag_type TagType>
    SubsystemBase& subsystem()
    {
        const type_hash type_id = type_hash_v<TagType>();

        auto it = subsystems.find(type_id);

        if(it == subsystems.end())
            ThrowNotFound<TagType>("subsystem not found: ");

        return *it->second;
    }

    template<is_tag_type Service>
    typename Service::type* service()
    {
        const type_hash type_id = type_hash_v<Service>();
        auto            it      = services.find(type_id);

        if(it == services.end())
            return nullptr;

        return C_DCAST<typename Service::type>(it->second);
    }

    /*!
     * \brief Point a service slot at another subsystem, returning the
     * previous holder so it can be wrapped.
     */
    template<is_tag_type Service>
    typename Service::type* replace_service(SubsystemBase* subsystem)
    {
        auto& slot     = services[type_hash_v<Service>()];
        auto* previous = slot ? C_DCAST<typename Service::type>(slot) : nullptr;
        slot           = subsystem;
        return previous;
    }

    template<is_subsystem Service>
    ServiceRef<Service> service_ref();

    template<class BaseType, bool Reversed = false>
    service_query<BaseType, Reversed> services_with();

    template<class BaseType>
    auto services_with(reverse_query_t);

    template<class BaseType>
    auto services_with(service_sort_predicate<BaseType> sorter);

    template<is_component_tag ComponentType>
    typename ComponentType::value_type* get(u64 id)
    {
        return container<ComponentType>().get(id);
    }

    template<is_component_tag ComponentType>
    typename ComponentType::value_type* get_at(u64 id, size_t offset)
    {
        return container<ComponentType>().get_at(id, offset);
    }

    void advance_frame()
    {
        for(auto& component : components)
            component.second->advance_frame();
    }

    EntityRef<EntityContainer> ref(Entity const& entity);
    EntityRef<EntityContainer> ref(u64 entity);

    template<is_tag_type ComponentTag>
    ComponentRef<EntityContainer, ComponentTag> ref_comp(u64 entity);

    template<is_matcher Matcher>
    void remove_subsystems_matching()
    {
        using subsystem_pair = decltype(subsystems)::value_type;

        auto it   = subsystems.begin();
        auto pred = [](subsystem_pair const& sub) {
            return Matcher::match(sub.second.get());
        };

        while(it != subsystems.end())
        {
            it = std::find_if(subsystems.begin(), subsystems.end(), pred);
            if(it != subsystems.end())
            {
                subsystems.erase(it);
                it = subsystems.begin();
            }
        }
    }

    EntityRef<EntityContainer> create_entity(EntityRecipe const& recipe);
    void remove_entity_if(std::function<bool(Entity const&)>&& predicate);
    std::vector<Entity>::const_iterator find_entity(u64 id) const;
    bool exists(u64 id) const;

    u64 tags_of(u64 id) const;

    /* Time tracking */
    void set_timestamp_provider(std::function<clock::time_point()>&& func)
    {
        time_stamp_source = std::move(func);
    }

    clock::duration epoch_offset() const
    {
        return time_offset;
    }

    /*!
     * \brief Move the epoch timestamps are measured from.
     */
    void set_epoch_offset(clock::duration offset)
    {
        time_offset = offset;
    }

    clock::time_point relative_timestamp() const
    {
        auto current_time = time_stamp_source();
        return current_time - time_offset;
    }

    size_t add_frame_end_callback(std::function<void()>&& cb)
    {
        frame_end_callbacks.emplace_back(std::move(cb));
        return frame_end_callbacks.size() - 1u;
    }

    void remove_frame_end_callback(size_t i)
    {
        frame_end_callbacks.at(i) = {};
    }

    std::string schedule_report();

    void set_worker_count(size_t count);

    size_t worker_count() const
    {
        return workers ? workers->size() : 0u;
    }

  private:
    using frame_hook =
        void (SubsystemBase::*)(ContainerProxy&, time_point const&);

    std::vector<sched::node> build_schedule_nodes(
        std::vector<SubsystemBase*> const& sorted);

    void update_schedule(std::vector<SubsystemBase*> const& sorted);

    void exec_batched(
        ContainerProxy&   proxy,
        time_point const& time,
        bool              measure,
        bool              reverse,
        frame_hook        hook,
        std::string_view  hook_name);

  private:
    /*! Containers by a few bits of their type's hash, as every component
     * read asks for one; where two share a slot the first has it */
    struct component_slot_t
    {
        type_hash               type{0};
        ComponentContainerBase* container{nullptr};
    };
    std::array<component_slot_t, 256> component_slots{};

    component_slot_t& component_slot(type_hash type)
    {
        return component_slots[(type ^ (type >> 8)) % component_slots.size()];
    }

    u64                 entity_counter; /*!< For enumerating entities */
    std::vector<Entity> entities;

    std::unordered_map<type_hash, std::unique_ptr<ComponentContainerBase>>
                                                                  components;
    std::unordered_map<type_hash, std::unique_ptr<SubsystemBase>> subsystems;
    std::vector<std::unique_ptr<EntityVisitorBase>>               visitors;
    std::unordered_map<type_hash, SubsystemBase*>                 services;

    std::function<clock::time_point()> time_stamp_source = []() {
        return clock::now();
    };
    clock::duration                    time_offset;
    std::vector<std::function<void()>> frame_end_callbacks;
    u64                                frames_elapsed{0};

    std::unique_ptr<sched::worker_pool>     workers;
    std::vector<SubsystemBase*>             scheduled;
    std::vector<sched::node>                schedule_nodes;
    std::vector<sched::batch>               schedule_batches;
    std::vector<sched::window>              schedule_windows;
    std::vector<std::vector<size_t>>        schedule_opens;
    std::vector<std::vector<size_t>>        schedule_closes;
    bool                                    schedule_offloads{false};
    std::vector<sched::worker_pool::job_id> schedule_jobs;
    bool                                    workers_configured{false};

  public:
    u32 debug_flags;
};

} // namespace compo
