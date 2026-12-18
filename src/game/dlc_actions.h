#pragma once

#include "dlc_catalog.h"

#include <cstdint>
#include <cstring>

namespace trinity::game::dlc
{
    // Which DLC unlock actions this build can actually perform.
    //
    // The gate is deliberately narrow: only the paths proven in this repo are
    // offered. A ship or a house is a gameplay-variable / actor-save concern and
    // no writer for either exists in this image (see
    // work/dlc-unlock-findings.md), so those land on NoNativePath rather than
    // being faked. What IS proven is Inventory::AddItemByKey / AddItem, and the
    // permanent-unlock item family (iteminfo type 54) is exactly how the game
    // itself hands out ship riding tokens - so granting the token is a real
    // action, not a placeholder.
    enum class Gate
    {
        Ready,
        NoItemTable,
        NoLiveTypeId,
        InventoryNotReady,
        UnsupportedRevision,
        NoNativePath,
    };

    struct ItemAction
    {
        Gate     gate = Gate::NoNativePath;
        uint16_t typeId = 0;       // live item-table row when registered
        uint32_t liveKey = 0;      // engine numeric key from authored-name registry
        int64_t  defaultCount = 1;
        bool     registered = false;
        bool     cached = false;   // ItemInfo row currently resident in RAM
        bool     canLazyLoad = false;
        bool     owned = false;    // currently present in any inventory storage
    };

    // Stable localization keys. Never a raw sentence: the caller wraps these in
    // LOC() so the text follows the player's language.
    inline const char* GateReason(Gate g)
    {
        switch (g)
        {
        case Gate::Ready:               return "Ready";
        case Gate::NoItemTable:         return "Item table unavailable";
        case Gate::NoLiveTypeId:        return "No live item id for this key";
        case Gate::InventoryNotReady:   return "Inventory not loaded yet";
        case Gate::UnsupportedRevision: return "Unsupported game revision";
        case Gate::NoNativePath:        return "No native path in this build";
        }
        return "No native path in this build";
    }

    namespace detail
    {
        inline bool FoldEqual(char a, char b)
        {
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
            return a == b;
        }

        inline bool StartsWith(const char* hay, const char* prefix)
        {
            if (!hay || !prefix) return false;
            for (; *prefix; ++hay, ++prefix)
                if (!*hay || !FoldEqual(*hay, *prefix)) return false;
            return true;
        }

        inline bool ContainsFold(const char* hay, const char* needle)
        {
            if (!hay || !needle || !*needle) return false;
            for (; *hay; ++hay)
            {
                const char* h = hay;
                const char* n = needle;
                while (*h && *n && FoldEqual(*h, *n)) { ++h; ++n; }
                if (!*n) return true;
            }
            return false;
        }
    }

    // Unlock tokens: iteminfo rows in the permanent-unlock family (type 54)
    // whose authored key names a ship essence. The authored key is the only
    // evidence used - the archive key is a table-local ordinal and means
    // nothing at runtime.
    inline bool IsShipUnlockToken(const Record& r)
    {
        if (r.name.empty()) return false;
        const char* name = r.name.c_str();
        if (!detail::StartsWith(name, "Essence_Riding_")) return false;
        return detail::ContainsFold(name, "Ship");
    }

    // The game's permanent-unlock item family. Prefix membership only: the
    // caller must still resolve each record against the live item table and
    // skip unresolvable keys, so no id is ever invented here.
    inline bool IsPermanentUnlockToken(const Record& r)
    {
        if (r.name.empty()) return false;
        const char* name = r.name.c_str();
        constexpr const char* prefixes[] = {
            "Permit_", "License_", "Inventory_Expansion_", "Pet_Slot_Expansion_", "Essence_Riding_",
        };
        for (const char* prefix : prefixes)
            if (detail::StartsWith(name, prefix)) return true;
        return false;
    }

    // Pure gate ordering, so the precedence is testable without a live game.
    //
    // Order, per the contract: revision support -> inventory ready -> the record
    // is resolvable against the item table -> a live type id exists -> Ready.
    //
    // `resolvable` means the record carries an authored key, so the item table
    // can be asked about it at all. It is deliberately NOT "the table is built":
    // asking Inventory whether its catalog is ready would build it, and probing
    // must not mutate anything. An empty name therefore maps to NoItemTable -
    // there is no key to resolve, which is the only table-unavailable state a
    // probe can observe without side effects.
    inline Gate ClassifyGate(bool revisionSupported, bool inventoryReady,
                             bool resolvable, bool typeIdFound)
    {
        if (!revisionSupported) return Gate::UnsupportedRevision;
        if (!inventoryReady)    return Gate::InventoryNotReady;
        if (!resolvable)        return Gate::NoItemTable;
        if (!typeIdFound)       return Gate::NoLiveTypeId;
        return Gate::Ready;
    }

    // Maps a DLC iteminfo record to the running item table. Uses the authored
    // name, never a raw archive key. Read-only: it probes state and never
    // triggers a catalog build, a refresh, or a write.
    ItemAction ProbeItem(const Record& r, bool checkOwned = false);

    // Resolves the game's own live localized item name (via LocManager) when
    // the row is cached in RAM. Returns false if unavailable; never invents text.
    bool ResolveLiveItemName(uint16_t typeId, char* out, size_t n);

    // Queues Inventory::AddItem once the gate is Ready. Returns false otherwise.
    bool GrantItem(const Record& r, int64_t count);
}
