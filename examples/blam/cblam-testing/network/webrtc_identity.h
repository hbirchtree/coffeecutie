#pragma once

#if defined(USE_NETWORKING)

#include <nlohmann/json.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct evp_pkey_st;

namespace webrtc_signaling {

enum class AuthType
{
    None,
    Ed25519,
    Invalid, /*!< Auth was asked for but did not parse: refuse to connect */
};

struct WebrtcAuth
{
    AuthType type = AuthType::None;
    /* Ed25519 public key, base64-decoded. */
    std::vector<uint8_t> ed25519_public_key;
};

struct ParsedWebRtcUrl
{
    std::string gateway_url;
    std::string server_id;
    WebrtcAuth  auth;
};

/*! Parse a WebRTC gateway URL of the forms:
 *   ws://host#serverId
 *   ws://host#serverId;auth=ed25519:base64publickey
 * The fragment is parsed locally: the gateway is sent the serverId, never
 * the key. */
ParsedWebRtcUrl parse_webrtc_url(std::string const& url);

/*! Parse one "auth=ed25519:<base64>" join parameter.
 * AuthType::None if it is not one, AuthType::Invalid if it is one but the
 * type or key is malformed. */
WebrtcAuth parse_auth_param(std::string_view param);

/*! A join string as the transports take it, from one in a blam:// link:
 *   blam://<ip:port>[;auth=ed25519:<key>]          -> ip:port#auth=...
 *   blam://<gateway host>#<serverId>[;auth=...]     -> wss://host#serverId;auth=...
 *   blam://ws://<gateway host>#<serverId>[;auth=...] (explicit scheme)
 * Percent escapes are decoded and "auth:" is taken for "auth=". A browser's
 * web+blam:// is the same. Anything without the scheme is returned as it is. */
std::string join_string_from_uri(std::string_view uri);

/*! Inverse of parse_auth_param. Empty for AuthType::None. */
std::string format_auth_param(WebrtcAuth const& auth);

/*! Empty on malformed input */
std::vector<uint8_t> hex_decode(std::string_view hex);

/*! What a server signs to prove to a gateway that it holds the key its
 *  serverId is registered under: the gateway's challenge nonce, bound to
 *  that id so the signature fits no other name. */
std::string gateway_registration_challenge(
    std::string_view serverId, std::string_view nonce);

/*! Produce a deterministic, compact JSON representation suitable for
 * signing/verification. Object keys are sorted recursively. */
std::string canonical_metadata_json(nlohmann::json const& meta);

/*! Derive a stable GNS identity string from an Ed25519 public key. */
std::string derive_identity_ed25519(std::vector<uint8_t> const& public_key);

/*! An Ed25519 private key, held in memory. Empty on failure. */
class Ed25519Key
{
  public:
    /*! Fresh key that lives only as long as this process */
    static Ed25519Key generate();
    /*! Load from PEM, generating and persisting one if the file does not
     *  exist */
    static Ed25519Key load_or_generate(std::string const& pem_path);

    explicit operator bool() const
    {
        return static_cast<bool>(m_key);
    }

    std::vector<uint8_t> public_key() const;
    /*! Base64 of public_key(), as the join string and the gateway carry it */
    std::string public_key_base64() const;
    /*! Empty on failure */
    std::vector<uint8_t> sign(std::string_view data) const;

  private:
    std::shared_ptr<evp_pkey_st> m_key;
};

/*! Sign metadata with Ed25519 */
nlohmann::json sign_metadata_ed25519(
    nlohmann::json meta, Ed25519Key const& key);

/*! Verify metadata signed with Ed25519. */
bool verify_metadata_ed25519(
    nlohmann::json const& meta, std::vector<uint8_t> const& public_key);

} // namespace webrtc_signaling

#endif
