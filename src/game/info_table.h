#pragma once

#include <cstdint>

#include "../mem/safe_memory.h"

namespace trinity::game
{
    struct InfoTableView
    {
        uintptr_t rows = 0;
        uint32_t count = 0;
        bool modern = false;

        uintptr_t Row(uint32_t index) const
        {
            if (index >= count || !mem::IsValidUserPtr(rows)) return 0;
            uintptr_t entry = 0;
            if (modern)
            {
                constexpr uintptr_t kCachedRowOffset = 0x20;
                constexpr uintptr_t kSlotStride = 0x30;
                if (rows > mem::kMaxPointer - kCachedRowOffset ||
                    index > (mem::kMaxPointer - rows - kCachedRowOffset) / kSlotStride ||
                    !mem::ReadPtr(rows + static_cast<uintptr_t>(index) * kSlotStride + kCachedRowOffset, &entry))
                    return 0;
            }
            else if (index > (mem::kMaxPointer - rows) / sizeof(uintptr_t) ||
                     !mem::ReadPtr(rows + static_cast<uintptr_t>(index) * sizeof(uintptr_t), &entry))
            {
                return 0;
            }
            return mem::IsValidUserPtr(entry) ? entry : 0;
        }
    };

    inline bool ReadInfoTable(uintptr_t table, InfoTableView& out, bool modern)
    {
        out = {};
        if (!mem::IsValidUserPtr(table)) return false;
        if (table > mem::kMaxPointer - (modern ? 0x20 : 0x60)) return false;

        InfoTableView result{};
        result.modern = modern;
        if (modern)
        {
            if (!mem::ReadPtr(table + 0x18, &result.rows) ||
                !mem::Read32(table + 0x20, &result.count) ||
                !mem::IsValidUserPtr(result.rows) || result.count == 0 || result.count > 500000)
                return false;
        }
        else
        {
            if (!mem::Read32(table + 0x08, &result.count) ||
                result.count == 0 || result.count > 500000)
                return false;
            if (!mem::ReadPtr(table + 0x58, &result.rows) || !mem::IsValidUserPtr(result.rows))
            {
                result.rows = 0;
                if (!mem::ReadPtr(table + 0x50, &result.rows) || !mem::IsValidUserPtr(result.rows))
                    return false;
            }
        }

        out = result;
        return true;
    }
}
