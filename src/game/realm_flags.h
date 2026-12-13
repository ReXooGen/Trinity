#pragma once

#include <Windows.h>
#include <cstdint>

namespace trinity::game
{
    struct RealmState
    {
        uintptr_t heapFlag = 0;
        uintptr_t globalsFlag = 0;
        uint8_t heapValue = 0;
        uint8_t globalsValue = 0;
    };

    namespace detail
    {
        inline bool ReadRealmByte(uintptr_t address, uint8_t* value)
        {
            if (!address || !value) return false;
            __try { *value = *reinterpret_cast<volatile uint8_t*>(address); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        inline bool WriteRealmByte(uintptr_t address, uint8_t value)
        {
            if (!address) return false;
            __try { *reinterpret_cast<volatile uint8_t*>(address) = value; return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        inline bool RestoreRealmBytes(const RealmState& previous)
        {
            const bool heapRestored = WriteRealmByte(previous.heapFlag, previous.heapValue);
            const bool globalsRestored = previous.globalsFlag == 0 ||
                WriteRealmByte(previous.globalsFlag, previous.globalsValue);
            return heapRestored && globalsRestored;
        }

        inline bool SwitchRealmBytes(uintptr_t heapFlag, uintptr_t globalsFlag,
                                     uint8_t value, RealmState& previous)
        {
            previous = {};
            if (value > 1 || !heapFlag || (globalsFlag && globalsFlag == heapFlag)) return false;

            RealmState saved{};
            saved.heapFlag = heapFlag;
            saved.globalsFlag = globalsFlag;
            if (!ReadRealmByte(heapFlag, &saved.heapValue) || saved.heapValue > 1 ||
                (globalsFlag && (!ReadRealmByte(globalsFlag, &saved.globalsValue) || saved.globalsValue > 1)))
                return false;

            const bool globalsChanged = !globalsFlag || WriteRealmByte(globalsFlag, value);
            const bool heapChanged = globalsChanged && WriteRealmByte(heapFlag, value);
            if (!globalsChanged || !heapChanged)
            {
                RestoreRealmBytes(saved);
                return false;
            }

            previous = saved;
            return true;
        }
    }
}
