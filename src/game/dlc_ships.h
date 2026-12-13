#pragma once

#include "dlc_catalog.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace trinity::game::dlc
{
    // One serialized row. True publishes a verified subset, not a complete row.
    bool DecodeShip(std::string_view table, const uint8_t* bytes, size_t size, Record& record);
}
