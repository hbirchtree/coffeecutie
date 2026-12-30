/* webrtc_identity.h without its crypto: the gateway knows the server by its
 * key and answers for us, so an address here never carries one */
#include "network/webrtc_identity.h"

namespace webrtc_signaling {

WebrtcAuth parse_auth_param(std::string_view)
{
    return {.type = AuthType::Invalid};
}

std::string join_string_from_uri(std::string_view uri)
{
    return std::string(uri);
}

std::string format_auth_param(WebrtcAuth const&)
{
    return {};
}

std::string derive_identity_ed25519(std::vector<uint8_t> const&)
{
    return {};
}

Ed25519Key Ed25519Key::generate()
{
    return {};
}

Ed25519Key Ed25519Key::load_or_generate(std::string const&)
{
    return {};
}

std::vector<uint8_t> Ed25519Key::public_key() const
{
    return {};
}

std::vector<uint8_t> Ed25519Key::sign(std::string_view) const
{
    return {};
}

} // namespace webrtc_signaling
