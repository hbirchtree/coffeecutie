#pragma once

/* No OpenSSL here: the gateway answers a server's password challenge for us,
 * and these fail whoever asks */

#include <cstring>

struct EVP_MD;

inline EVP_MD const* EVP_sha256()
{
    return nullptr;
}
inline int RAND_bytes(unsigned char*, int)
{
    return 0;
}
inline int PKCS5_PBKDF2_HMAC(
    char const*, int, unsigned char const*, int, int, EVP_MD const*, int, unsigned char*)
{
    return 0;
}
inline unsigned char* HMAC(
    EVP_MD const*, void const*, int, unsigned char const*, size_t, unsigned char*, unsigned int*)
{
    return nullptr;
}
inline int CRYPTO_memcmp(void const* a, void const* b, size_t size)
{
    return std::memcmp(a, b, size);
}
