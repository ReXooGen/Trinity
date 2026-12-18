#pragma once
#include <cstdint>
#include <cstring>
#include "../mem/safe_memory.h"
#include "info_keys.h"

namespace trinity::game
{
    // Modern rows retain numeric keys; authored identity comes only from the
    // native CharacterInfo name map, never equipment IDs or localized labels.
    inline int ReadNativeCharacterIdentityWithProfile(uintptr_t owner, uintptr_t tableGlobal, uintptr_t keyOff,
        bool modern, const InfoKeyRegistryProfile& profile, InfoKeyHashFn hash)
    {
        using namespace trinity::mem;
        uintptr_t sub = 0, status = 0, back = 0, table = 0, defs = 0;
        uintptr_t def = 0, textObject = 0, text = 0;
        uint16_t row = 0;
        uint32_t count = 0;
        if (!IsValidUserPtr(owner) || !IsValidUserPtr(tableGlobal) ||
            !ReadPtr(owner + 0x68, &sub) || !IsValidUserPtr(sub) ||
            !ReadPtr(sub + 0x20, &status) || !IsValidUserPtr(status) ||
            !ReadPtr(status + 8, &back) || back != owner ||
            !Read16(status + 0x30, &row) ||
            !ReadPtr(tableGlobal, &table) || !IsValidUserPtr(table)) return -1;

        if (modern)
        {
            InfoTableView view{};
            uint32_t actualKey = 0;
            if (keyOff != 0 || !ReadInfoTable(table, view, true) || view.count > 65536 ||
                row >= view.count || !(def = view.Row(row)) || !Read32(def, &actualKey) || !actualKey) return -1;
            constexpr const char* names[] = {"Kliff", "Damian", "Oongka"};
            uint32_t namedKeys[3]{};
            for (unsigned i = 0; i < 3; ++i)
                if (!ResolveAuthoredInfoKey(profile, names[i], namedKeys[i], hash)) return -1;
            if (namedKeys[0] == namedKeys[1] || namedKeys[0] == namedKeys[2] || namedKeys[1] == namedKeys[2]) return -1;
            const int identity = actualKey == namedKeys[0] ? 0 : actualKey == namedKeys[1] ? 1 : actualKey == namedKeys[2] ? 2 : -1;
            if (identity < 0) return -1;
            uint32_t revalidated = 0;
            if (!ResolveAuthoredInfoKey(profile, names[identity], revalidated, hash) || revalidated != actualKey) return -1;

            uintptr_t current = 0; uint16_t currentRow = 0; uint32_t currentKey = 0;
            InfoTableView currentView{};
            if (!ReadPtr(owner + 0x68, &current) || current != sub ||
                !ReadPtr(sub + 0x20, &current) || current != status ||
                !ReadPtr(status + 8, &current) || current != owner ||
                !Read16(status + 0x30, &currentRow) || currentRow != row ||
                !ReadPtr(tableGlobal, &current) || current != table ||
                !ReadInfoTable(table, currentView, true) || currentView.rows != view.rows || currentView.count != view.count ||
                currentView.Row(row) != def || !Read32(def, &currentKey) || currentKey != actualKey) return -1;
            return identity;
        }

        if (!Read32(table + 8, &count) || !count || count > 65536 || row >= count ||
            !ReadPtr(table + 0x58, &defs) || !IsValidUserPtr(defs) ||
            !ReadPtr(defs + uintptr_t{row} * 8, &def) || !IsValidUserPtr(def) ||
            !ReadPtr(def + keyOff, &textObject) || !IsValidUserPtr(textObject) ||
            !ReadPtr(textObject, &text) || !IsValidUserPtr(text)) return -1;

        char key[64]{};
        if (!ReadCString(text, key, sizeof(key))) return -1;
        const int identity = std::strcmp(key, "Kliff") == 0 ? 0 :
            std::strcmp(key, "Damian") == 0 ? 1 : std::strcmp(key, "Oongka") == 0 ? 2 : -1;
        if (identity < 0) return -1; // NPCs/clones/unknown never fall back to gear.

        uintptr_t current = 0;
        uint16_t currentRow = 0;
        uint32_t currentCount = 0;
        if (!ReadPtr(owner + 0x68, &current) || current != sub ||
            !ReadPtr(sub + 0x20, &current) || current != status ||
            !ReadPtr(status + 8, &current) || current != owner ||
            !Read16(status + 0x30, &currentRow) || currentRow != row ||
            !ReadPtr(tableGlobal, &current) || current != table ||
            !Read32(table + 8, &currentCount) || currentCount != count ||
            !ReadPtr(table + 0x58, &current) || current != defs ||
            !ReadPtr(defs + uintptr_t{row} * 8, &current) || current != def ||
            !ReadPtr(def + keyOff, &current) || current != textObject ||
            !ReadPtr(textObject, &current) || current != text) return -1;
        return identity;
    }

    inline void WarmNativeCharacterIdentity()
    {
        (void)info_keys_detail::Profile(InfoKeyTable::Character);
        (void)info_keys_detail::NativeHash();
    }

    inline int ReadNativeCharacterIdentity(uintptr_t owner, uintptr_t tableGlobal, uintptr_t keyOff = 8, bool modern = false)
    {
        if (!modern) return ReadNativeCharacterIdentityWithProfile(owner, tableGlobal, keyOff, false, {}, nullptr);
        const auto& profile = info_keys_detail::Profile(InfoKeyTable::Character);
        const auto hash = info_keys_detail::NativeHash();

        // Fast reload-validated negative filter for NPCs: validate the live
        // registry + single published name-map metadata against cached protagonist
        // keys so non-playable actors reject in O(1) without 3 hash-table walks.
        // Any positive match still runs full live ReadNativeCharacterIdentityWithProfile.
        using namespace trinity::mem;
        if (keyOff == 0 && hash)
        {
            uintptr_t sub = 0, status = 0, back = 0, table = 0, def = 0;
            uint16_t row = 0;
            uint32_t actualKey = 0;
            InfoTableView view{};
            if (!IsValidUserPtr(owner) || !IsValidUserPtr(tableGlobal) ||
                !ReadPtr(owner + 0x68, &sub) || !IsValidUserPtr(sub) ||
                !ReadPtr(sub + 0x20, &status) || !IsValidUserPtr(status) ||
                !ReadPtr(status + 8, &back) || back != owner ||
                !Read16(status + 0x30, &row) ||
                !ReadPtr(tableGlobal, &table) || !IsValidUserPtr(table) ||
                !ReadInfoTable(table, view, true) || view.count > 65536 ||
                row >= view.count || !(def = view.Row(row)) ||
                !Read32(def, &actualKey) || !actualKey)
                return -1;

            struct ProtagonistKeyCache
            {
                uintptr_t regArray = 0, owner0 = 0, buckets0 = 0, nodes0 = 0;
                uint32_t  regCount = 0, bucketCount0 = 0, mapCount0 = 0;
                uint32_t  keys[3] = {};
                bool      valid = false;
            };
            static thread_local ProtagonistKeyCache cache{};
            info_keys_detail::Registry reg{};
            if (info_keys_detail::ReadRegistry(profile, reg) && reg.count == 1)
            {
                uintptr_t regOwner = 0, cb = 0, vt = 0;
                info_keys_detail::NameMap map{};
                if (ReadPtr(reg.array, &regOwner) && ReadPtr(reg.array + 8, &cb) && cb == profile.callback &&
                    ReadPtr(regOwner, &vt) && vt == profile.ownerVtable &&
                    info_keys_detail::ReadMap(regOwner, map))
                {
                    if (!cache.valid || cache.regArray != reg.array || cache.regCount != reg.count ||
                        cache.owner0 != regOwner || cache.buckets0 != map.buckets || cache.nodes0 != map.nodes ||
                        cache.bucketCount0 != map.bucketCount || cache.mapCount0 != map.count)
                    {
                        cache.valid = false;
                        constexpr const char* names[] = {"Kliff", "Damian", "Oongka"};
                        uint32_t resolved[3]{};
                        bool ok = true;
                        for (unsigned i = 0; i < 3; ++i)
                            ok &= ResolveAuthoredInfoKey(profile, names[i], resolved[i], hash);
                        if (ok && resolved[0] != resolved[1] && resolved[0] != resolved[2] && resolved[1] != resolved[2])
                        {
                            cache.regArray = reg.array;
                            cache.regCount = reg.count;
                            cache.owner0 = regOwner;
                            cache.buckets0 = map.buckets;
                            cache.nodes0 = map.nodes;
                            cache.bucketCount0 = map.bucketCount;
                            cache.mapCount0 = map.count;
                            cache.keys[0] = resolved[0];
                            cache.keys[1] = resolved[1];
                            cache.keys[2] = resolved[2];
                            cache.valid = true;
                        }
                    }
                    if (cache.valid &&
                        actualKey != cache.keys[0] && actualKey != cache.keys[1] && actualKey != cache.keys[2])
                        return -1;
                }
            }
        }

        return ReadNativeCharacterIdentityWithProfile(owner, tableGlobal, keyOff, true, profile, hash);
    }
}
