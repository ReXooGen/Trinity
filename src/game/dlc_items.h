#pragma once

#include "dlc_catalog.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace trinity::game::dlc
{
    // One serialized row, not a resident object. True means a verified subset.
    bool DecodeItem(std::string_view table, const uint8_t* bytes, size_t size, Record& record);
    void ResolveItemDetails(const std::vector<Record>& records, Record& record);
}
