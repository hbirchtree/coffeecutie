#pragma once

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

/* A join password never goes on the wire. The server sends a nonce and the
 * client answers with a MAC of it, keyed from the password; both are bound to
 * the server's public key, so an answer is worth nothing to another server. */
namespace password_auth {

using bytes_t = std::array<uint8_t, 32>;

/* Slows guessing the password from one captured answer */
constexpr int kdf_rounds = 100'000;

inline std::optional<bytes_t> fresh_nonce()
{
    bytes_t nonce{};
    if(RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1)
        return std::nullopt;
    return nonce;
}

namespace detail {

inline std::vector<uint8_t> labelled(
    std::string_view label, std::span<const uint8_t> first, std::span<const uint8_t> second = {})
{
    std::vector<uint8_t> out(label.begin(), label.end());
    out.insert(out.end(), first.begin(), first.end());
    out.insert(out.end(), second.begin(), second.end());
    return out;
}

} // namespace detail

/* What a password is worth at one server. Slow: once per game, not per join */
inline std::optional<bytes_t> derive_key(std::string_view password, std::span<const uint8_t> server_key)
{
    auto const salt = detail::labelled("blam-password-kdf-v1", server_key);
    bytes_t    key{};
    if(PKCS5_PBKDF2_HMAC(
           password.empty() ? "" : password.data(),
           static_cast<int>(password.size()),
           salt.data(),
           static_cast<int>(salt.size()),
           kdf_rounds,
           EVP_sha256(),
           static_cast<int>(key.size()),
           key.data()) != 1)
        return std::nullopt;
    return key;
}

/* The answer to one nonce */
inline std::optional<bytes_t> prove(
    bytes_t const& key, bytes_t const& nonce, std::span<const uint8_t> server_key)
{
    auto const   message = detail::labelled("blam-password-proof-v1", nonce, server_key);
    bytes_t      proof{};
    unsigned int size = 0;
    if(!HMAC(
           EVP_sha256(),
           key.data(),
           static_cast<int>(key.size()),
           message.data(),
           message.size(),
           proof.data(),
           &size) ||
       size != proof.size())
        return std::nullopt;
    return proof;
}

/* In constant time */
inline bool same(bytes_t const& a, bytes_t const& b)
{
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

} // namespace password_auth
