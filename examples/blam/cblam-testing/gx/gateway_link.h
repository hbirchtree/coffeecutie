#pragma once

#include <optional>
#include <string>

namespace compo {
struct EntityContainer;
}

namespace gx::link {

struct config_t
{
    std::string gateway; /*!< ip[:port] */
    std::string server;  /*!< ip:port, or empty for the gateway's own */
};

/*! From a line "gateway-ip[:port] [server-ip:port]"; brings the adapter up */
bool configure(std::string const& line);
/*! What to join, if there is a gateway */
std::optional<std::string> server();

/*! Has the gateway keep our place while a map loads and nothing listens */
void alloc_link(compo::EntityContainer& e);

} // namespace gx::link
