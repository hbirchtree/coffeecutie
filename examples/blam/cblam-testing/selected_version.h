#pragma once

#include <blam/volta/blam_versions.h>

#include <string_view>

#ifndef BLAM_HALO_VERSION
#define BLAM_HALO_VERSION pc_version_t
#endif

using halo_version                    = blam::BLAM_HALO_VERSION;
constexpr halo_version halo_version_v = halo_version();

/* What servers list themselves under: only the same version can join */
constexpr std::string_view halo_version_name = [] {
    switch(halo_version::version_v)
    {
    case blam::version_t::xbox:
        return "xbox";
    case blam::version_t::pc:
        return "pc";
    case blam::version_t::custom_edition:
        return "custom";
    case blam::version_t::mcc:
        return "mcc";
    case blam::version_t::trial:
        return "trial";
    default:
        return "";
    }
}();
