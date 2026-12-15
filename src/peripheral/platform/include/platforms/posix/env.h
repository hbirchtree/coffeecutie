#pragma once

#include <peripherals/base.h>
#include <peripherals/error/result.h>
#include <peripherals/stl/types.h>
#include <platforms/file.h>
#include <url/url.h>

#include <stdlib.h>

namespace platform::env::posix {

using stl_types::failure;
using stl_types::result;
using stl_types::success;

using posix_error = int;

FORCEDINLINE std::optional<std::string> var(std::string const& var)
{
    /* secure_getenv() is in glibc since 2.17. Maemo 5 has 2.5 */
#if defined(COFFEE_EMSCRIPTEN) || defined(COFFEE_APPLE) || \
    defined(COFFEE_ANDROID) || defined(COFFEE_MINGW64) ||  \
    defined(COFFEE_MINGW32) || defined(COFFEE_MAEMO)
    if(auto out = ::getenv(var.c_str()))
#else
    if(auto out = ::secure_getenv(var.c_str()))
#endif
        return out;
    return std::nullopt;
}

FORCEDINLINE std::optional<posix_error> set_var(
    std::string const& var, std::optional<std::string> const& val)
{
#if !defined(COFFEE_MINGW64) && !defined(COFFEE_MINGW32)
    if(val.has_value())
    {
        if(::setenv(var.c_str(), val.value().c_str(), 1))
            return std::nullopt;
    } else
        ::unsetenv(var.c_str());
#endif
    return std::nullopt;
}

FORCEDINLINE result<url::Url, posix_error> home_dir()
{
    if(auto home = var("HOME"); home.has_value())
        return success(url::constructors::MkSysUrl(home.value()));
    else
        return failure(EINVAL);
}

} // namespace platform::env::posix
