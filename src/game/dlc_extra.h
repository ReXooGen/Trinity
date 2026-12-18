#pragma once

#include "dlc_catalog.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace trinity::game::dlc
{
    // Decodes verified PE 1.0.0.4014 serialized body rows for housing,
    // gameplay variables, entitlements, drop sets, and achievements.
    bool DecodeExtra(std::string_view table, const uint8_t* bytes, size_t size, Record& record);
}
