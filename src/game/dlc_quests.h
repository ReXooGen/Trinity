#pragma once

#include "dlc_catalog.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace trinity::game::dlc {

// bytes is exactly the header's decoded body span, not the entire table.
bool DecodeQuest(std::string_view table, const uint8_t* bytes, size_t size, Record& record);

} // namespace trinity::game::dlc
