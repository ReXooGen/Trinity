#include "inventory.h"
#include "inventory_scan.h"

#include <Windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <thread>
#include <string>
#include <chrono>

#include <MinHook.h>
#include <intrin.h>

#include "offsets.h"
#include "player.h"
#include "equipment.h"
#include "equipment_table.h"
#include "actor_registry.h"
#include "info_table.h"
#include "native_character_identity.h"
#include "dye.h"
#include "item_names.h"
#include "../mem/scanner.h"
#include "../mem/safe_memory.h"
#include "../mem/hooks.h"
#include "../core/logger.h"
#include "../core/text.h"
#include "../core/state.h"
#include "../core/version_detect.h"

namespace trinity::game
{
    using mem::Read64;
    using mem::Read32;
    using mem::Read16;
    using mem::Read8;
    using mem::ReadPtr;
    using mem::Write64;
    using mem::Write32;
    using mem::Write16;
    using mem::Write8;
    using mem::WritePtr;
    using mem::ReadCString;

    inline uintptr_t SlotStride() { return core::GetSlotStride(); }

    namespace
    {
        // --- Live handles (set on the game thread by the hook) --------------
        static int64_t g_walletSpoofValue = -1;
        static int64_t g_campSpoofAddedValue = 0;
        using GetMoney_t = int64_t(__fastcall*)(void* rcx);
        GetMoney_t oGetMoney1 = nullptr;
        GetMoney_t oGetMoney2 = nullptr;
        GetMoney_t oGetMoney3 = nullptr;

        static int64_t __fastcall hkGetMoney1(void* rcx) { return g_walletSpoofValue != -1 ? g_walletSpoofValue : oGetMoney1(rcx); }
        static int64_t __fastcall hkGetMoney2(void* rcx) { return g_walletSpoofValue != -1 ? g_walletSpoofValue : oGetMoney2(rcx); }
        static int64_t __fastcall hkGetMoney3(void* rcx) { return g_walletSpoofValue != -1 ? g_walletSpoofValue : oGetMoney3(rcx); }

        using GetItemQty_t = int64_t(__fastcall*)(void* container, uint16_t typeId, void* keyPtr);
        using GetHolder_t  = void*(__fastcall*)(void* container);
        // Per-holder insert: (bucket, err, CONTAINER, itemArr, i16, out, c, c, c).
        // Full 9-arg prototype so the trampoline forwards every argument.
        using HolderInsert_t = void*(__fastcall*)(void*, void*, void*, void*, uint16_t,
                                                  void*, uint8_t, uint8_t, uint8_t);
        // Transaction commit: (holder, err, CONTAINER, items, out, c, c).
        using Commit_t = void*(__fastcall*)(void*, void*, void*, void*, void*, void*, void*, void*, void*, void*, void*, void*);
        // The game's own slot-expansion setter (kSig_InvSetExpandSlots).
        // TU 2.02: (holder, &err, bucketType, expansionCount) - 4 args; the
        // dead 3rd pointer arg of the TU<=2.01 prototype is gone and
        // bucketType moved into r8 (see offsets.h). `count` is the expansion
        // beyond _defaultSlotCount, not the cap.
        using SetExpandSlots_20202_t = void*(__fastcall*)(void*, int*, uint16_t, uint16_t);
        using SetExpandSlots_t = void*(__fastcall*)(void*, int*, void*, uint16_t, uint16_t);
        // --- The add-item primitives (see the add-item note in offsets.h) ----
        // Resolved, not hooked: we CALL these. oHolderInsert above doubles as
        // the insert PLANNER - it is the same function (kSig_InvHolderInsert),
        // and calling its trampoline runs the original without re-entering our
        // own capture hook.
        using ItemValueCtor_t   = void*(__fastcall*)(void* itemVal, uint16_t* typeId, int64_t qty);
        using CommitPlacement_t = void*(__fastcall*)(void* holder, int* err, void* unused,
                                                     void* placement, uint16_t slotIdx,
                                                     uint16_t pad, void* vec1, void* vec2);
        using CommitPlacement4_t = void*(__fastcall*)(void* holder, int* err, void* placement, uint16_t slotIdx);
        using CommitPlacement207_t = void*(__fastcall*)(void* bucket, int* err, void* placement,
                                                       uint16_t slotIdx, uint8_t holderFlag);
        using HolderPlacementFlag_t = uint8_t(__fastcall*)(void* holder);
        using BucketTypeForItem_t = void*(__fastcall*)(void* holder, uint16_t* out,
                                                      uint16_t typeId, uint8_t variant);
        using ItemInfoGetOrLoadRow_t = void*(__fastcall*)(void* itemTable, uint32_t rowIndex);
        using FreePlacements_t  = void(__fastcall*)(void* vec);
        using ItemValueDtor_t   = void(__fastcall*)(void* itemVal);
        GetItemQty_t      oGetItemQty      = nullptr;
        GetHolder_t       oGetHolder       = nullptr;
        HolderInsert_t    oHolderInsert    = nullptr;
        Commit_t          oCommit          = nullptr;
        SetExpandSlots_20202_t oSetExpandSlots20202 = nullptr;
        SetExpandSlots_t      oSetExpandSlots      = nullptr;
        ItemValueCtor_t   oItemValueCtor   = nullptr;
        CommitPlacement_t oCommitPlacement = nullptr;
        CommitPlacement4_t oCommitPlacement4 = nullptr;
        CommitPlacement207_t oCommitPlacement207 = nullptr;
        HolderPlacementFlag_t oHolderPlacementFlag = nullptr;
        BucketTypeForItem_t oBucketTypeForItem = nullptr;
        ItemInfoGetOrLoadRow_t oItemInfoGetOrLoadRow = nullptr;
        uintptr_t g_gvTableGlobal = 0;
        FreePlacements_t  oFreePlacements  = nullptr;
        ItemValueDtor_t   oItemValueDtor   = nullptr;
        void*          g_qtyTarget   = nullptr;
        void*          g_insTarget   = nullptr;
        void*          g_commitTarget = nullptr;
        void*          g_expandTarget = nullptr;

        std::atomic<uintptr_t> g_holder{0};
        std::atomic<ULONGLONG> g_holderTick{0};

        // --- Candidate containers seen on the game thread -------------------
        // Every distinct container the commit hook observes, with the holder it
        // resolved to, recorded WITHOUT any filtering. Filtering at capture time
        // is what used to lose the server container: it is committed at load
        // BEFORE the client container exists, so any "is this the client?" test
        // is guaranteed to fail exactly when it matters. We record blind here
        // and work out which is the server one later, in ServerHolder(), once
        // the client side is resolvable. See kSig_InvCommit for the evidence.
        // `tick` is when the pair was captured, and exists so a candidate can be
        // aged before its liveness is judged: a container is not possessed the
        // instant it is created, so a just-captured entry looks dead to
        // IsLiveCharacter for a moment. Pruning on that would throw away the
        // load-time server capture - the one capture that matters.
        struct Candidate { uintptr_t container; uintptr_t holder; ULONGLONG tick; };
        constexpr int       kMaxCandidates = 16;
        constexpr ULONGLONG kCandGraceMs   = 10000; // before a corpse counts as one
        Candidate            g_cand[kMaxCandidates] = {};
        std::atomic<int>     g_candCount{0};
        CRITICAL_SECTION     g_candLock;
        bool                 g_candLockInit = false;

        // The server-authority holder: resolved lazily from g_cand, then cached.
        // A quantity edit must be written to BOTH holders or the per-frame
        // reconcile reverts it. g_serverContainer is the container that produced
        // it, kept so the cache can be RE-VALIDATED rather than trusted: the
        // holder alone cannot tell us it is still alive (freed memory can still
        // read back as a structurally sane bucket array), but its container can
        // - see IsLiveCharacter.
        std::atomic<uintptr_t> g_serverHolder{0};
        std::atomic<uintptr_t> g_serverContainer{0};
        std::atomic<ULONGLONG> g_serverTick{0};

        // Address of the core global singleton pointer (resolved once from
        // kSig_InvCoreGlobal at Install). Enables holder resolution by a pure
        // pointer walk, independent of the hook ever firing.
        uintptr_t g_coreGlobal = 0;

        // Address at which the item-info table object pointer is stored
        // (resolved once from the "iteminfo" string anchor at Install).
        uintptr_t g_itemTableGlobal = 0;
        uintptr_t g_characterTableGlobal = 0; // resolved at install; identity does no scans

        // Same, for the "ItemGroupInfo" table (the inventory category tree), the
        // "stringinfo" table (icon sprite names), the "InventoryInfo" table
        // (what each storage is called) and the localisation manager (real
        // display names). All optional: without them items fall back to
        // prettified keys in one "Uncategorised" group, storages to their engine
        // key, and nothing draws an icon.
        uintptr_t g_grpTableGlobal = 0;
        uintptr_t g_strTableGlobal = 0;
        uintptr_t g_invTableGlobal = 0;
        uintptr_t g_locMgrGlobal   = 0;

        // --- Global table overrides (Max Stack Size) --------------------------
        // Original per-row values, captured lazily the FIRST time a row is
        // ever overridden this session, so disabling the toggle later restores
        // true vanilla values rather than whatever was last written. Sized to
        // the table's row count on first use; index is the row number, same as
        // DefForRow's `row` parameter.
        std::vector<int64_t> g_origMaxStack;
        std::vector<uint8_t> g_origApplyCap;
        std::vector<bool>    g_stackCaptured;

        // --- Slot Size override (live bucket fields, not a table) ------------
        // These live on the SAME bucket objects the rest of this file already
        // walks, keyed by bucket address (stable for the session) rather than
        // a table row - captured lazily, same reasoning as the stack-size
        // vectors above.
        //
        // We capture the EXPANSION count (kOff_InvBucket_ExpandSlots), not the
        // cap, because that is the value the engine actually stores; the cap
        // is derived from it. Restoring the expansion through the game's own
        // setter puts every dependent field back consistently, which poking
        // the cap back could not do - see offsets.h.
        //
        // Keyed by bucket address AND storage type, not address alone: loading
        // a save FREES every bucket and builds new ones, so an address can be
        // recycled by a different storage. Matching the type too means a stale
        // entry from a previous load can never hand back another storage's
        // expansion count. (Restores only ever walk live buckets, so stale
        // entries are otherwise inert - they simply stop matching.)
        struct BucketCap { uintptr_t bucket; uint16_t type; uint16_t origExpand; };
        std::vector<BucketCap> g_origBucketCap;

        // Guards g_origBucketCap: Tick() (game thread) captures and restores,
        // while hkSetExpandSlots refreshes entries from whichever thread the
        // engine stamps expansions on - the server realm's sync runs off the
        // game thread, so these genuinely race without it.
        CRITICAL_SECTION g_capLock;
        bool             g_capLockInit = false;

        bool FindOrigBucketCap(uintptr_t bucket, uint16_t type, uint16_t* out)
        {
            if (!g_capLockInit) return false;
            EnterCriticalSection(&g_capLock);
            bool found = false;
            for (const auto& e : g_origBucketCap)
                if (e.bucket == bucket && e.type == type) { *out = e.origExpand; found = true; break; }
            LeaveCriticalSection(&g_capLock);
            return found;
        }

        // First-touch capture for Tick()'s apply path: record the bucket's
        // current expansion once, so a later restore has the vanilla value.
        // A single lock hold covers the lookup and the insert, so a hook
        // refresh landing in between cannot duplicate the entry.
        void CaptureOrigExpandOnce(uintptr_t bucket, uint16_t type)
        {
            if (!g_capLockInit) return;
            EnterCriticalSection(&g_capLock);
            bool have = false;
            for (const auto& e : g_origBucketCap)
                if (e.bucket == bucket && e.type == type) { have = true; break; }
            uint16_t orig = 0;
            if (!have && Read16(bucket + kOff_InvBucket_ExpandSlots, &orig))
                g_origBucketCap.push_back({ bucket, type, orig });
            LeaveCriticalSection(&g_capLock);
        }

        // Refresh-or-insert for the expansion-setter hook: the engine just
        // told us this storage's TRUE vanilla expansion, which beats whatever
        // we captured earlier (the player may have consumed an expansion item
        // since) - so an existing entry is overwritten, not kept.
        void UpsertOrigExpand(uintptr_t bucket, uint16_t type, uint16_t vanilla)
        {
            if (!g_capLockInit) return;
            EnterCriticalSection(&g_capLock);
            bool have = false;
            for (auto& e : g_origBucketCap)
                if (e.bucket == bucket && e.type == type) { e.origExpand = vanilla; have = true; break; }
            if (!have)
                g_origBucketCap.push_back({ bucket, type, vanilla });
            LeaveCriticalSection(&g_capLock);
        }

        // Edge-tracking for Tick(): only re-walk the (potentially thousands of
        // rows) table when what we last successfully applied differs from what
        // the toggle currently wants - never every frame.
        bool    g_stackApplied  = false;
        int64_t g_stackAppliedVal = 0;
        bool    g_slotApplied     = false;
        int     g_slotAppliedVal  = 0;
        // Set by the UI thread when Slot Size is toggled; consumed by Tick on
        // the GAME thread. The bucket half of SetAllSlotSizes may now grow a
        // slot array through the engine's reallocator, which must never run on
        // the render thread (see GrowSlotArray).
        std::atomic<bool> g_slotDirty{ false };

        // Transaction guard: set while the engine's commit function is active.
        // All periodic container writes (RepairUsedSlots, SetAllSlotSizes, etc.)
        // must check this flag and SKIP to avoid racing with quest/trade/reward
        // transactions that read container metadata for packet validation.
        std::atomic<unsigned> g_commitActive{0}; // nesting/concurrent hook depth
        std::atomic<uint64_t> g_inventoryMutation{1};

        void EnsureTablesResolved();
        void ResolveItemInfoLazyLoader();
        bool ValidModernItemRow(uint16_t typeId);

        bool ModernInfo()
        {
            const uint16_t r = core::GetGameVersion().revision;
            return r == 4014 || r == 4090;
        }
        uintptr_t ItemCapOffset() { return ModernInfo() ? kOff_ItemDef_ApplyMaxStackCap_TU207 : kOff_ItemDef_ApplyMaxStackCap; }
        uintptr_t InventoryDefaultOffset() { return ModernInfo() ? kOff_InvDef_DefaultSlots_TU207 : kOff_InvDef_DefSlots; }
        uintptr_t InventoryMaxOffset() { return ModernInfo() ? kOff_InvDef_MaxSlots_TU207 : kOff_InvDef_MaxSlots; }
        bool InventoryWritesAllowed()
        {
            const auto& version = core::GetGameVersion();
            return version.isSupported && (version.revision <= 4014 || version.revision == 4090);
        }
        std::atomic<uint64_t> g_authoredItemEpoch{1};

        // Resolve a def pointer out of one of the shared-layout "*info" tables.
        bool DefForRow(uintptr_t tableGlobal, uint16_t row, uintptr_t* out)
        {
            if (!tableGlobal) return false;
            uintptr_t table = 0;
            if (!ReadPtr(tableGlobal, &table) || table < kMinPointer) return false;
            InfoTableView view{};
            if (!ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014)) return false;
            const uintptr_t def = view.Row(row);
            if (def < kMinPointer) return false;
            *out = def;
            return true;
        }

        // A plain string field: fieldAddr -> string object -> char*. Shared by
        // every *info row's _stringKey and by stringinfo's _buffer.
        bool StringField(uintptr_t fieldAddr, char* out, size_t n)
        {
            uintptr_t strObj = 0;
            if (!ReadPtr(fieldAddr, &strObj)) return false;
            uintptr_t buf = 0;
            if (!ReadPtr(strObj, &buf)) return false; // *strObj = char*
            return ReadCString(buf, out, n);
        }

        // Build an owned name snapshot once per published-map/table binding.
        // This avoids reverse-scanning every authored node for each catalog row.
        bool ModernItemKey(uint32_t key, char* out, size_t n, bool* pending = nullptr)
        {
            using namespace info_keys_detail;
            if (pending) *pending = false;
            if (!out || !n) return false;
            out[0] = 0;
            struct Binding { uintptr_t entry = 0, owner = 0; NameMap map{}; };
            struct Name { uint32_t key = 0, order = 0; size_t binding = 0; NameNode node{}; std::string text; };
            struct Snapshot
            {
                Registry registry{};
                uintptr_t table = 0, rows = 0;
                uintptr_t worldOwner = 0;
                uint32_t count = 0;
                std::vector<Binding> bindings;
                std::vector<Name> names;
                bool valid = false;
                bool building = false;
                uint32_t registration = 0, nodeIndex = 0;
                ULONGLONG lastSlice = 0;
            };
            // Catalog and native requests run on different threads. Publish one
            // owned snapshot, not a second cold cache on the game thread.
            static SRWLOCK lock = SRWLOCK_INIT;
            AcquireSRWLockExclusive(&lock);
            struct Unlock { SRWLOCK* lock; ~Unlock() { ReleaseSRWLockExclusive(lock); } } unlock{&lock};
            static Snapshot cache;
            const auto& profile = Profile(InfoKeyTable::Item);
            const auto hash = NativeHash();
            Registry registry{};
            uintptr_t table = 0;
            InfoTableView rows{};
            if (!hash || !ReadRegistry(profile, registry) || !ReadPtr(g_itemTableGlobal, &table) ||
                !ReadInfoTable(table, rows, true)) { cache.valid = false; cache.building = false; return false; }
            bool current = (cache.valid || cache.building) && cache.registry.array == registry.array && cache.registry.count == registry.count &&
                cache.table == table && cache.rows == rows.rows && cache.count == rows.count &&
                cache.worldOwner == Player::GetControlledOwner();
            if (current)
                for (const auto& binding : cache.bindings)
                    if (!SameRegistry(profile, registry, binding.entry, binding.owner) || !SameMap(binding.map))
                    { current = false; break; }
            if (!current)
            {
                cache.valid = false;
                cache.names.clear(); cache.bindings.clear();
                cache.registration = 0; cache.nodeIndex = 0; cache.building = true; cache.lastSlice = 0;
                cache.registry = registry; cache.table = table; cache.rows = rows.rows; cache.count = rows.count;
                cache.worldOwner = Player::GetControlledOwner();
            }
            if (!cache.valid)
            {
                const ULONGLONG now = GetTickCount64();
                if (cache.lastSlice && now - cache.lastSlice < 16)
                { if (pending) *pending = true; return false; }
                cache.lastSlice = now;
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
                uint32_t order = static_cast<uint32_t>(cache.names.size());
                for (uint32_t r = cache.registration; r < registry.count; ++r)
                {
                    const uintptr_t entry = registry.array + size_t{r} * 0x20;
                    uintptr_t owner = 0, callback = 0, vtable = 0;
                    if (!ReadPtr(entry, &owner) || !ReadPtr(entry + 8, &callback) || callback != profile.callback ||
                        !ReadPtr(owner, &vtable) || vtable != profile.ownerVtable) return false;
                    NameMap map{};
                    uint32_t count = 0;
                    if (!Read32(owner + 0x3C, &count)) return false;
                    if (!count) return false;
                    if (!ReadMap(owner, map)) return false;
                    const size_t binding = r;
                    if (cache.bindings.size() == r)
                    {
                        if (cache.names.size() + map.count > kMaxEntries) return false;
                        cache.bindings.push_back({entry, owner, map});
                        cache.names.reserve(cache.names.size() + map.count);
                    }
                    for (uint32_t i = cache.nodeIndex; i < map.count; ++i)
                    {
                        if (i != cache.nodeIndex && std::chrono::steady_clock::now() >= deadline)
                        {
                            cache.registration = r; cache.nodeIndex = i;
                            if (pending) *pending = true;
                            return false;
                        }
                        uintptr_t node = 0;
                        if (!ReadPtr(map.nodes + size_t{i} * 8, &node)) return false;
                        if (!node) continue;
                        Name name{};
                        char text[kNameCapacity]{};
                        if (!ReadName(node, text, name.node)) return false;
                        const size_t length = std::strlen(text);
                        uint32_t actual = 0;
                        if (!Lookup(map, text, hash(text, length), actual) || actual != name.node.key ||
                            !SameNode(name.node, text)) return false;
                        name.key = actual; name.order = order++; name.binding = binding;
                        name.text.assign(text, length);
                        cache.names.push_back(std::move(name));
                    }
                    if (!SameMap(map) || !SameRegistry(profile, registry, entry, owner)) return false;
                    cache.nodeIndex = 0; cache.registration = r + 1;
                }
                std::sort(cache.names.begin(), cache.names.end(), [](const Name& a, const Name& b) {
                    return a.key != b.key ? a.key < b.key : a.order < b.order;
                });
                Registry finalRegistry{};
                uintptr_t finalTable = 0;
                InfoTableView finalRows{};
                if (!ReadRegistry(profile, finalRegistry) || finalRegistry.array != registry.array || finalRegistry.count != registry.count ||
                    !ReadPtr(g_itemTableGlobal, &finalTable) || finalTable != table || !ReadInfoTable(finalTable, finalRows, true) ||
                    finalRows.rows != rows.rows || finalRows.count != rows.count || cache.worldOwner != Player::GetControlledOwner())
                { cache.valid = false; cache.building = false; return false; }
                cache.valid = true;
                cache.building = false;
                g_authoredItemEpoch.fetch_add(1, std::memory_order_release);
            }
            if (!key) return true; // binding-only refresh for the owned catalog
            const auto found = std::lower_bound(cache.names.begin(), cache.names.end(), key,
                [](const Name& name, uint32_t value) { return name.key < value; });
            if (found == cache.names.end() || found->key != key) return false;
            const auto& binding = cache.bindings[found->binding];
            uint32_t actual = 0;
            const size_t length = found->text.size();
            if (length >= n) return false;
            if (!SameNode(found->node, found->text.c_str()) || !SameMap(binding.map) ||
                !SameRegistry(profile, registry, binding.entry, binding.owner) ||
                !Lookup(binding.map, found->text.c_str(), hash(found->text.c_str(), length), actual) || actual != key)
            { cache.valid = false; return false; }
            std::memcpy(out, found->text.c_str(), length + 1);
            return true;
        }

        // --- Item name (engine key) via the iteminfo table ------------------
        // typeId -> def -> string object -> char* key. All reads guarded.
        bool KeyForType(uint16_t typeId, char* out, size_t n)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false;
            if (ModernInfo())
            {
                uint32_t key = 0;
                return Read32(def, &key) && ModernItemKey(key, out, n);
            }
            return StringField(def + kOff_ItemDef_Key, out, n);
        }

        // --- Localised text (see kSig_LocStringGet) --------------------------
        // Replicates the engine's own getter as guarded reads. `structAddr` is
        // any 32-byte localised-string field (ItemInfo._itemName,
        // ItemGroupInfo._groupName, ...). The blob bounds check is load-bearing:
        // text is interned lazily, and a string that has not been interned yet
        // stores -1, which fails the check and makes us fall back rather than
        // read a wild pointer.
        bool LocString(uintptr_t structAddr, char* out, size_t n)
        {
            if (!g_locMgrGlobal) return false;
            uintptr_t provider = 0;
            if (!ReadPtr(structAddr, &provider) || provider < kMinPointer) return false;
            uint32_t off = 0;
            if (!Read32(provider + kOff_LocProv_Offset, &off)) return false;
            uintptr_t mgr = 0;
            if (!ReadPtr(g_locMgrGlobal, &mgr) || mgr < kMinPointer) return false;

            // TU 2.00.00+ (PE >= 2625): string pool is stored directly on LocManager
            // (mgr + 0x58 = char* pool base, mgr + 0x60 = uint32_t size).
            uintptr_t data = 0;
            uint32_t  size = 0;
            if (ReadPtr(mgr + 0x58, &data) && Read32(mgr + 0x60, &size) && data >= kMinPointer && size > 0)
            {
                if (off < size && ReadCString(data + off, out, n) && out[0] != 0)
                    return true;
            }

            // Legacy fallback (TU <= 1.18): mgr + 0x58 points to Blob object (+0x00 char* data, +0x08 uint32 size).
            uintptr_t blob = 0;
            if (ReadPtr(mgr + kOff_LocMgr_Blob, &blob) && blob >= kMinPointer)
            {
                if (Read32(blob + kOff_LocBlob_Size, &size) && off < size)
                {
                    if (ReadPtr(blob + kOff_LocBlob_Data, &data) && data >= kMinPointer)
                    {
                        if (ReadCString(data + off, out, n) && out[0] != 0)
                            return true;
                    }
                }
            }
            return false;
        }

        bool DisplayNameForType(uint16_t typeId, char* out, size_t n)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false;
            return LocString(def + kOff_ItemDef_Name, out, n);
        }

        // --- The game's own category tree ------------------------------------
        // An item lists the ItemGroupInfo rows it belongs to; _orderIndex says
        // what each one is (see offsets.h). Of those: 65535 never displays,
        // <=5 is the top tab, and the smallest of the rest is the category the
        // inventory shows. `tab` is optional - some items have no top tab.
        struct Category { uint16_t row; uint16_t order; uint16_t tabRow; uint16_t tabOrder; };
        constexpr Category kNoCategory{ 0xFFFF, kGrpOrder_Internal, 0xFFFF, kGrpOrder_Internal };

        bool GroupOrder(uint16_t row, uint16_t* order)
        {
            uintptr_t grp = 0;
            if (!DefForRow(g_grpTableGlobal, row, &grp)) return false;
            return Read16(grp + (ModernInfo() ? kOff_GrpDef_Order_TU207 : kOff_GrpDef_Order), order);
        }

        Category RootForItem(uint16_t typeId)
        {
            struct RootCache
            {
                uintptr_t table = 0, rows = 0;
                uint32_t count = 0;
                std::vector<Category> items;
            };
            static RootCache cache;
            uintptr_t table = 0;
            InfoTableView view{};
            if (!ReadPtr(g_grpTableGlobal, &table) || !ReadInfoTable(table, view, true)) return kNoCategory;
            if (cache.table != table || cache.rows != view.rows || cache.count != view.count)
            {
                std::vector<Category> items(UINT16_MAX, kNoCategory);
                for (uint32_t row = 0; row < view.count; ++row)
                {
                    const uintptr_t def = view.Row(row);
                    uint16_t order = 0;
                    if (!def || !Read16(def + kOff_GrpDef_Order_TU207, &order) || !order || order > kGrpOrder_MaxTopTab) continue;
                    uintptr_t data = 0; uint32_t count = 0;
                    if (!ReadPtr(def + 0x48, &data) || !Read32(def + 0x50, &count) || count > UINT16_MAX) continue;
                    for (uint32_t i = 0; i < count; ++i)
                    {
                        uint16_t item = UINT16_MAX;
                        if (Read16(data + size_t{i} * 2, &item) && item < items.size() && order < items[item].tabOrder)
                            items[item] = {UINT16_MAX, kGrpOrder_Internal, static_cast<uint16_t>(row), order};
                    }
                }
                cache.table = table; cache.rows = view.rows; cache.count = view.count;
                cache.items = std::move(items);
            }
            return typeId < cache.items.size() ? cache.items[typeId] : kNoCategory;
        }


        bool CategoryOfType(uint16_t typeId, Category* out)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false;
            uintptr_t rows = 0;
            uint32_t  count = 0;
            const uintptr_t groups = ModernInfo() ? kOff_ItemDef_Groups_TU207 : kOff_ItemDef_Groups;
            if (!ReadPtr(def + groups + kOff_Vec_Data, &rows)) return false;
            if (!Read32(def + groups + kOff_Vec_Count, &count)) return false;
            if (rows < kMinPointer || count == 0 || count > 4096) return false;

            Category c = kNoCategory;
            for (uint32_t i = 0; i < count; ++i)
            {
                uint16_t row = 0, order = 0;
                if (!Read16(rows + static_cast<uintptr_t>(i) * 2, &row)) continue;
                if (!GroupOrder(row, &order) || order == kGrpOrder_Internal) continue;
                if (order <= kGrpOrder_MaxTopTab)
                {
                    if (order < c.tabOrder) { c.tabRow = row; c.tabOrder = order; }
                }
                else if (order < c.order) { c.row = row; c.order = order; }
            }
            if (c.row == 0xFFFF) return false;
            if (ModernInfo() && c.tabRow == UINT16_MAX)
            {
                const Category root = RootForItem(typeId);
                c.tabRow = root.tabRow; c.tabOrder = root.tabOrder;
            }
            *out = c;
            return true;
        }

        void Prettify(const char* key, char* out, size_t n);

        void CleanCategoryFallback(char* label, size_t n)
        {
            // The engine keys are identifiers rather than prose. Normalize
            // their common vocabulary only when localisation is unavailable;
            // real translated category names never pass through this function.
            struct Rename { const char* from; const char* to; };
            static constexpr Rename exact[] = {
                { "Ammo",             "Ammunition" },
                { "bag",              "Bags" },
                { "ETC Ku Ku Pot All", "Kuku Pot (All)" },
                { "Ku Ku Pot",        "Kuku Pot" },
                { "ETC Lure",         "Lures" },
                { "trade Unpack",     "Unpacked Trade Goods" },
                { "trade Packed",     "Packed Trade Goods" },
                { "Animal Item",      "Animal Items" },
                { "Goods",            "Trade Goods" },
                { "Equip Weapon One Hand",        "One-Handed Weapons" },
                { "Equip Weapon Shield",          "Shields" },
                { "Equip Armor Shield",           "Shields" },
                { "Equip Armor Player Shield",    "Shields" },
                { "Equip Shield",                 "Shields" },
                { "Weapon Shield",                "Shields" },
                { "Armor Shield",                 "Shields" },
                { "Equip Weapon Two Hand",        "Two-Handed Weapons" },
                { "Equip Weapon Range",           "Ranged Weapons" },
                { "Equip Weapon One Hand Dagger", "Daggers" },
                { "Equip Armor Player Helm",      "Helmets" },
                { "Equip Armor Player Armor",     "Armor" },
                { "Equip Armor Player Cloak",     "Cloaks" },
                { "Equip Armor Player Gloves",    "Gloves" },
                { "Equip Armor Player Boots",     "Boots" },
                { "Equip Accessory Necklace",     "Necklaces" },
                { "Equip Accessory Ring",         "Rings" },
                { "Equip Accessory Glasses",      "Glasses" },
                { "Equip Accessory Mask",         "Masks" },
                { "Equip Back Pack",              "Backpacks" },
                { "Equip Riding",                 "Riding Gear" },
                { "Equip Pet Armor",              "Pet Armor" },
                { "Vehicle Special",              "Special Vehicles" },
                { "Korea Food",                   "Korean Food" },
                { "Potion",                       "Potions" },
                { "Food Horse",                   "Horse Food" },
                { "Material Food",                "Food Materials" },
                { "Material Medical",             "Medical Materials" },
                { "Material Object",              "Objects" },
                { "ETC Book",                     "Books" },
                { "ETC Book Recipe",              "Recipe Books" },
                { "ETC Craft Recipe",             "Crafting Recipes" },
                { "ETC Treasure Map",             "Treasure Maps" },
                { "ETC Document",                 "Documents" },
                { "ETC Document Wall Paper",      "Wall Documents" },
                { "ETC Document Wanted",          "Wanted Posters" },
                { "Equip Tool",                   "Tools" },
                { "Money",                        "Currency" },
                { "ETC Quest Memory",             "Quest Memories" },
                { "ETC Quest Equip Special Boss", "Special Boss Quest Equipment" },
                { "ETC Key",                      "Keys" },
                { "Sealed Artifact",              "Sealed Artifacts" },
                { "Control",                      "Controls" },
            };
            for (const Rename& r : exact)
                if (_stricmp(label, r.from) == 0)
                {
                    snprintf(label, n, "%s", r.to);
                    return;
                }

            // Title-case ordinary lowercase words while preserving deliberate
            // all-caps abbreviations such as ETC, HP and MP.
            bool wordStart = true;
            for (char* p = label; *p; ++p)
            {
                if (*p == ' ' || *p == '-' || *p == '(') { wordStart = true; continue; }
                if (wordStart && islower(static_cast<unsigned char>(*p)))
                    *p = static_cast<char>(toupper(static_cast<unsigned char>(*p)));
                wordStart = false;
            }
        }

        bool GroupName(uint16_t row, char* out, size_t n)
        {
            uintptr_t grp = 0;
            if (!DefForRow(g_grpTableGlobal, row, &grp)) return false;

            // 1. Clean game engine key (e.g. "ItemGroup_Equip_Weapon_One_Hand", "ItemGroup_SubCategory_Armor_Shield")
            char key[160]{};
            if (!ModernInfo() && StringField(grp + kOff_GrpDef_Key, key, sizeof(key)) && key[0] != 0)
            {
                const char* readable = key;
                constexpr const char* kSub = "ItemGroup_SubCategory_";
                constexpr const char* kCat = "ItemGroup_Category_";
                constexpr const char* kAny = "ItemGroup_";
                if (_strnicmp(key, kSub, strlen(kSub)) == 0) readable += strlen(kSub);
                else if (_strnicmp(key, kCat, strlen(kCat)) == 0) readable += strlen(kCat);
                else if (_strnicmp(key, kAny, strlen(kAny)) == 0) readable += strlen(kAny);
                if (*readable)
                {
                    Prettify(readable, out, n);
                    CleanCategoryFallback(out, n);
                    if (out[0] != 0 && strlen(out) < 40 && !strstr(out, ".") && !strstr(out, ","))
                        return true;
                }
            }

            // 2. Localized title (validated: reject descriptions/sentences with periods)
            char loc[160]{};
            if (LocString(grp + kOff_GrpDef_Name, loc, sizeof(loc)) && loc[0] != 0 && strlen(loc) < 40 && !strstr(loc, "."))
            {
                snprintf(out, n, "%s", loc);
                return true;
            }

            return out[0] != 0;
        }

        static bool ContainsSubstringCi(const char* str, const char* sub)
        {
            if (!str || !sub || !*sub) return false;
            const size_t slen = strlen(sub);
            for (const char* p = str; *p; ++p)
            {
                if (_strnicmp(p, sub, slen) == 0)
                    return true;
            }
            return false;
        }

        static bool ContainsWord(const char* str, const char* word)
        {
            if (!str || !word || !*word) return false;
            const size_t wlen = strlen(word);
            for (const char* p = str; *p; ++p)
            {
                if (_strnicmp(p, word, wlen) == 0)
                {
                    const bool leftOk = (p == str) || !isalnum(static_cast<unsigned char>(*(p - 1)));
                    const bool rightOk = (*(p + wlen) == 0) || !isalnum(static_cast<unsigned char>(*(p + wlen)));
                    if (leftOk && rightOk) return true;
                }
            }
            return false;
        }

        const char* DeduceCategoryFromItem(const char* key, const char* name)
        {
            if (!key) key = "";
            if (!name) name = "";

            auto matchKey = [&](const char* pat) -> bool {
                return ContainsSubstringCi(key, pat);
            };

            auto match = [&](const char* pat) -> bool {
                return ContainsSubstringCi(key, pat) || ContainsSubstringCi(name, pat);
            };

            auto matchWordKey = [&](const char* word) -> bool {
                return ContainsWord(key, word);
            };

            auto matchWord = [&](const char* word) -> bool {
                return ContainsWord(key, word) || ContainsWord(name, word);
            };

            // 1. Genuine Socketable Abyss Gear
            if ((matchKey("AbyssGear") || matchKey("Item_Stat_AbyssGear") || matchKey("Item_Skill_AbyssGear") ||
                 matchKey("Item_Passive_AbyssGear") || matchKey("Item_Active_AbyssGear")) &&
                !match("Box") && !match("Chest") && !match("Recipe") && !match("Blueprint"))
            {
                return "Abyss Gear";
            }

            // 2. Visione Chips & Sealed Artifacts
            if (matchKey("Visione_Chip") || matchKey("Visione") || matchKey("Sealed") || matchKey("Artifact") ||
                matchKey("AbyssArtifact") || matchKey("Abyss_Artifact") || matchKey("Abyss_Cell") || matchKey("AbyssCell") ||
                matchKey("Abyss_Transporter") || matchKey("AbyssStone") || matchKey("Abyss_InfiniteStat") ||
                matchWord("Rune") || matchWord("Relic") || matchWord("Orb") || matchWord("Totem") || matchWord("Idol") ||
                matchWord("Tablet") || matchWord("Slate") || matchWord("Charm") || matchWord("Reliquary") ||
                match("Ancient_Sculpture") || matchWord("Effigy"))
            {
                return "Sealed Artifacts";
            }

            // 3. Special Boss Quest Equipment
            if (matchKey("Special_Boss") || matchKey("SpecialBoss") || matchKey("Boss_Reward") || matchKey("Quest_Equip_Special"))
                return "Special Boss Quest Equipment";

            // 4. Controls
            if (matchKey("GantryCrane") || matchKey("Control") || matchWord("Controller") || matchWord("Remote") ||
                matchWord("Switch") || matchWord("Lever"))
                return "Controls";

            // 5. Kuku Pot (All)
            if (matchKey("KuKuPot_All") || matchKey("KuKu_Pot_All") || matchKey("KuKu_Item") ||
                matchKey("CraftingRecipe_Kuku_Pot") || matchKey("KuKu_ATAG") || match("KuKu Transmission"))
                return "Kuku Pot (All)";

            // 6. Kuku Pot
            if (matchKey("KuKuPot") || matchKey("KuKu_Pot") || matchWord("KuKu"))
                return "Kuku Pot";

            // 7. Lures
            if (matchKey("Lure") || matchWord("Lure") || matchWord("Bait") || matchWord("Decoy") ||
                matchKey("Trap_Insect") || match("Bandellure"))
                return "Lures";

            // 8. Recipe Books
            if ((match("Recipe") || match("Blueprint")) && match("Book"))
                return "Recipe Books";

            // 9. Crafting Recipes & Blueprints
            if (matchKey("CraftingRecipe") || matchKey("Recipe") || matchKey("Blueprint") || matchKey("Schematic") ||
                matchWord("Recipe") || matchWord("Blueprint") || matchWord("Schematic"))
                return "Crafting Recipes";

            // 10. Treasure Maps
            if (matchKey("Treasure") || matchWord("Treasure") || matchWord("Map") || matchWord("Chart"))
                return "Treasure Maps";

            // 11. Wanted Posters
            if (matchKey("Wanted") || matchWord("Wanted"))
                return "Wanted Posters";

            // 12. Wall Documents
            if (matchKey("WallPaper") || matchKey("Wallpaper") || (matchWord("Wall") && matchWord("Document")) ||
                matchWord("Poster") || matchWord("Posters") || matchKey("BoardPaper"))
                return "Wall Documents";

            // 13. Quest Memories, Notice Papers, Letters, Clues
            if (matchKey("NoticePaper") || matchKey("Memory") || matchKey("Quest") || matchKey("Mission") || matchKey("Bounty") ||
                matchKey("Clue") || matchKey("Evidence") || matchKey("Interaction") || matchKey("Trigger") || matchKey("Gimmick") ||
                matchKey("Cutscene") || matchKey("Request") || matchKey("Notice") || matchKey("Friendly_") ||
                matchWord("Notice") || matchWord("Clue") || matchWord("Evidence") || matchWord("Bounty") || matchWord("Memory") ||
                matchWord("Whereabouts") || matchWord("Profiling") || matchWord("Observation"))
                return "Quest Memories";

            // 14. Books
            if (matchWord("Book") || matchWord("Tome") || matchWord("Journal") || matchWord("Diary") || matchWord("Ledger"))
                return "Books";

            // 15. Documents
            if (matchKey("LostLetter") || matchKey("Letter") || matchKey("Document") || matchKey("Order") ||
                matchWord("Document") || matchWord("Scroll") || matchWord("Note") || matchWord("Letter") || matchWord("Paper") ||
                matchWord("Contract") || matchWord("Treaty") || matchWord("Page") || matchWord("Script") || matchWord("Epistle") ||
                matchWord("Records") || matchWord("Archive") || matchWord("Report") || matchWord("Sighting") || matchWord("Guide") ||
                matchWord("Manual") || matchWord("Pamphlet") || matchWord("Leaflet") || matchWord("Memo") || matchWord("Dispatch") ||
                matchWord("Log") || matchWord("Form") || matchWord("Orders"))
                return "Documents";

            // 16. Packed Trade Goods
            if (matchKey("PackedInVehicle") || matchKey("Packaged") || matchKey("Pack_Trade") || matchKey("Trade_Packed") || matchWord("Freight"))
                return "Packed Trade Goods";

            // 17. Unpacked Trade Goods
            if (matchKey("Trade_Armor") || matchKey("Trade_Weapon") || matchKey("Unpack") || matchKey("Unpacked"))
                return "Unpacked Trade Goods";

            // 18. Animal Items (Insects, small wildlife, frogs, lizards, birds, carcasses)
            if (matchKey("Animal") || matchWord("Carcass") ||
                matchKey("Item_88_Butterfly") || matchKey("Item_Axolotl") || matchKey("Item_Baby_Hedgehog") ||
                matchKey("Item_BananaSpider") || matchKey("Item_Banded_Peacock") || matchKey("Item_Bee") ||
                matchKey("Item_Beetle") || matchKey("Item_BlackTail_Flycatcher") || matchKey("Item_Black_Centipede") ||
                matchKey("Item_BlueJay") || matchKey("Item_Blue_Pansy_Butterfly") || matchKey("Item_Bumblebee") ||
                matchKey("Item_Bunting_Bird") || matchKey("Item_Butterfly") || matchKey("Item_Camel_Cricket") ||
                matchKey("Item_Chameleon") || matchKey("Item_Checkered_White") || matchKey("Item_Cockroach") ||
                matchKey("Item_Colias_Nastes") || matchKey("Item_Common_Buckeye") || matchKey("Item_Common_Green_Birdwing") ||
                matchKey("Item_Common_Nawab") || matchKey("Item_Crimson_Patch") || matchKey("Item_Desert_Orange_tip") ||
                matchKey("Item_Diana_Fritillary") || matchKey("Item_Eastern_Comma") || matchKey("Item_Eastern_Tailed_Blue") ||
                matchKey("Item_Eastern_Tiger_Swallowtail") || matchKey("Item_Firefly") || matchKey("Item_Flying_Squirrel") ||
                matchKey("Item_Frilled_Lizard") || matchKey("Item_Giant_Salamander") || matchKey("Item_Gnat") ||
                matchKey("Item_GnatWide") || matchKey("Item_Goanna") || matchKey("Item_GrassHopper") ||
                matchKey("Item_Great_Purple_Hairstreak") || matchKey("Item_Grizzled_Skipper") || matchKey("Item_Guava_Skipper") ||
                matchKey("Item_Hila_Lizard") || matchKey("Item_Hornet") || matchKey("Item_House_Centipede") ||
                matchKey("Item_Hypaurotis_Crysalus") || matchKey("Item_Iguana") || matchKey("Item_JijeongLeaf_Insect") ||
                matchKey("Item_Kallima_Inachus") || matchKey("Item_Little_Metalmark") || matchKey("Item_Longhorn_Beetle") ||
                matchKey("Item_Longtailedtit") || matchKey("Item_Luna_Moth") || matchKey("Item_Lycaena_Phlaeas") ||
                matchKey("Item_Malachite") || matchKey("Item_Meerkat") || matchKey("Item_Milbert_Tortoiseshell") ||
                matchKey("Item_Mole") || matchKey("Item_Monarch") || matchKey("Item_Moth") || matchKey("Item_Muskrat") ||
                matchKey("Item_Myscelia_Ethusa") || matchKey("Item_Neophasia_Terlooii") || matchKey("Item_Orange_Barred_Sulphur") ||
                matchKey("Item_Oriole") || matchKey("Item_Ornythion_Swallowtail") || matchKey("Item_Oxpecker") ||
                matchKey("Item_Painted_Lady") || matchKey("Item_Pipevine_Swallowtail") || matchKey("Item_Polydamas_Swallowtail") ||
                matchKey("Item_Possum") || matchKey("Item_Purple_Emperor") || matchKey("Item_Rat") ||
                matchKey("Item_Red_Spotted_Purple") || matchKey("Item_Red_Squirrel") || matchKey("Item_Regal_Fritillary") ||
                matchKey("Item_Rhinoceros_Beetle") || matchKey("Item_Ruddy_Daggerwing") || matchKey("Item_Salamander") ||
                matchKey("Item_Sea_Siater") || matchKey("Item_Silkworm_Moth") || matchKey("Item_Sleepy_Orange") ||
                matchKey("Item_Snail") || matchKey("Item_Snow_Chipmunk") || matchKey("Item_Snowy_Plover") ||
                matchKey("Item_Spicebush_Swallowtail") || matchKey("Item_Squirrel") || matchKey("Item_Stag_Beetle") ||
                matchKey("Item_Theona_Checkerspot") || matchKey("Item_Tiger_Mimic_Queen") || matchKey("Item_Viceroy") ||
                matchKey("Item_WhiteWing_Flycatcher") || matchKey("Item_White_M_Hairstreak") || matchKey("Item_White_Peacock") ||
                matchKey("Item_Zebra_Heliconian") || matchKey("Item_Zebra_Swallowtail") || matchKey("Item_dragonfly") ||
                matchKey("burrowingtoad") || matchKey("centipede") || matchKey("greenfrog") || matchKey("scorpion") || matchKey("toad") ||
                matchWord("Butterfly") || matchWord("Beetle") || matchWord("Centipede") || matchWord("Spider") ||
                matchWord("Cricket") || matchWord("Lizard") || matchWord("Salamander") || matchWord("Moth") ||
                matchWord("Flycatcher") || matchWord("Oriole") || matchWord("Oxpecker") || matchWord("Plover") ||
                matchWord("Redstart") || matchWord("Tit") || matchWord("Chipmunk") || matchWord("Squirrel") ||
                matchWord("Opossum") || matchWord("Meerkat") || matchWord("Muskrat") || matchWord("Mole") ||
                matchWord("Toad") || matchWord("Frog") || matchWord("Scorpion") || matchWord("Dragonfly") ||
                matchWord("Swallowtail"))
            {
                return "Animal Items";
            }

            // 19. Collection (Statues, props, ceramics, furniture, lamps, decor)
            if (matchKey("Collection_Prop_") || matchKey("Prop_") || matchKey("Item_Background_Breakable_") ||
                matchKey("Item_bookcase_") || matchKey("Item_closet_") || matchKey("Crow_Bell") || matchKey("Crow_Thurible") || matchKey("Goblin_Pot") ||
                matchWord("Doll") || matchWord("Toy") || matchWord("Figurine") || matchWord("Statue") ||
                matchWord("Ceramic") || matchWord("Pottery") || matchWord("Vase") || matchWord("Jar") ||
                matchWord("Bottle") || matchWord("Goblet") || matchWord("Bowl") || matchWord("Candelabra") ||
                matchWord("Furnishing") || matchWord("Furniture") || matchWord("Decor") || matchWord("Collection") ||
                matchWord("Beaker") || matchWord("Plate") || matchWord("Mortar") || matchWord("Saucer") ||
                matchWord("Trophy") || matchWord("Mirror") || matchWord("Dresser") || matchWord("Chair") ||
                matchWord("Table") || matchWord("Cabinet") || matchWord("Bench") || matchWord("Desk") ||
                matchWord("Chandelier") || matchWord("Stand") || matchWord("Painting") || matchWord("Sculpture") ||
                matchWord("Bed") || matchWord("Lamp") || matchWord("Candle") || matchWord("Prop") ||
                matchWord("Bookshelf") || matchWord("Wardrobe") || matchWord("Censer") || matchWord("Bells") ||
                matchWord("Fan") || matchWord("Pot") || matchWord("Cup"))
            {
                return "Collection";
            }

            // 20. Trade Goods (Commercial cargo, trade packs, barter commodities)
            if (matchKey("Trade_") || matchKey("Goods_") || matchKey("Item_Trade_") ||
                matchWord("Trade") || matchWord("Goods") || matchWord("Cargo") || matchWord("Crate") || matchWord("Bundle") ||
                matchWord("Merchandise") || matchWord("Delivery") || matchWord("Commodity") || matchWord("Export") || matchWord("Import") ||
                matchWord("Parcel") || matchWord("Transport") || matchWord("Bale") || matchWord("Barter") || matchWord("Coffer") ||
                matchWord("Container") || matchWord("Basket"))
            {
                return "Trade Goods";
            }

            // 21. Bags
            if (matchKey("Inventory_Bag") || matchKey("Expand_Bag") || matchKey("Slot_Bag") || _stricmp(key, "bag") == 0 || matchKey("Item_Set_"))
                return "Bags";

            // 22. Backpacks
            if (matchKey("Equip_BackPack") || matchWord("Backpack") || matchWord("BackPack") || matchWord("Knapsack") || matchWord("Rucksack") ||
                matchWord("Resonator") || (matchWord("Bag") && !match("Aging")))
                return "Backpacks";

            // 23. Pet Armor
            if (matchKey("PetArmor_") || matchKey("Pet_Armor") || matchKey("Cat_Armor") || matchKey("Dog_Armor") ||
                (matchWord("Pet") && (matchWord("Armor") || matchWord("Outfit") || matchWord("Hat") || matchWord("Helm"))))
                return "Pet Armor";

            // 24. Riding Gear
            if (matchKey("HorseArmor") || matchKey("Horse_Armor") || matchKey("Equip_Riding") ||
                matchWord("Saddle") || matchWord("Barding") || matchWord("Stirrup") || matchWord("Harness") ||
                matchWord("Horseshoe") || matchWord("Horseshoes") || matchWord("Riding") || matchWord("Mount") || matchWord("Ibex") || matchWord("Rein"))
                return "Riding Gear";

            // 25. Special Vehicles
            if (matchKey("Vehicle_") || matchWord("Vehicle") || matchWord("Wagon") || matchWord("Cart") || matchWord("Ship") || matchWord("Boat"))
                return "Special Vehicles";

            // 26. Ammunition (Cannonballs, bombs, arrows, bullets, shells)
            if (matchKey("CannonBall") || matchKey("Bullet") || matchKey("Arrow") || matchKey("Ammo") ||
                matchKey("Bomb") || matchKey("Explosive") ||
                matchWord("Cannonball") || matchWord("Cannonballs") || matchWord("Arrow") || matchWord("Arrows") ||
                matchWord("Bolt") || matchWord("Bolts") || matchWord("Bullet") || matchWord("Bullets") ||
                matchWord("Shell") || matchWord("Shells") || matchWord("Ammo") || matchWord("Ammunition") ||
                matchWord("Bomb") || matchWord("Explosive") ||
                matchWord("Projectile") || matchWord("Cartridge") || matchWord("Pellet") || matchWord("Quiver"))
            {
                return "Ammunition";
            }

            // 27. Keys & Access Permits
            if (matchKey("Key") || matchKey("Pass") || matchKey("Permit") || matchKey("License") ||
                matchWord("Key") || matchWord("Lockpick") || matchWord("Token") || matchWord("Pass") || matchWord("Emblem") ||
                matchWord("Crest") || matchWord("Badge") || matchWord("Seal") || matchWord("Sigil") || matchWord("Permission") ||
                matchWord("Ticket") || matchWord("Stamp") || matchWord("License") || matchWord("Permit"))
            {
                return "Keys";
            }

            // 28. Tools (Equip_Tool, Logging axes, Mallets, Fishing rods, Sickles, Hoes, Pickaxes, Chainsaws, Knuckledrills)
            if (matchKey("Equip_Tool") || matchKey("Equip_Felling_Axe") || matchKey("Equip_Work_Hammer") ||
                matchKey("Fishing_Rod") || matchKey("ItemCatch_FishingRod") || matchKey("Hammer_Craft") ||
                matchKey("Demeniss_Chainsaw") || matchKey("Mining_Drill") || matchKey("Equip_Broom") || matchKey("Equip_Rake") ||
                matchKey("Equip_TriRake") || matchKey("Equip_Stick") || matchKey("Equip_Trumpet") || matchKey("WarRobot_RepairTool") ||
                matchWord("Pickaxe") || matchWord("Pick") || matchWord("Sickle") || matchWord("Hoe") ||
                matchWord("Fishing") || matchWord("Chisel") || matchWord("Trowel") || matchWord("Shovel") ||
                matchWord("Saw") || matchWord("Chainsaw") || matchWord("Drill") || matchWord("Needle") || matchWord("Trap") || matchWord("Torch") || matchWord("Lighter") ||
                matchWord("Flute") || matchWord("Lute") || matchWord("Instrument") || matchWord("Drum") || matchWord("Lantern") ||
                matchWord("Bucket") || matchWord("Picket") || matchWord("Net") || matchWord("Whistle") ||
                matchWord("Compass") || matchWord("Spyglass") || matchWord("Telescope") || matchWord("Grindstone") ||
                matchWord("Anvil") || matchWord("Scissors") || matchWord("Spade") || matchWord("Mallet") ||
                matchWord("Broom") || matchWord("Rake") || matchWord("Pitchfork") || matchWord("Cane") || matchWord("Trumpet") || matchWord("Pincers") || matchWord("Welder") ||
                (matchWord("Logging") && matchWord("Axe")))
            {
                return "Tools";
            }

            // 29. Shields
            if (matchKey("OneHandShield") || matchKey("OneHandTowerShield") || matchKey("TowerShield") ||
                matchKey("Equip_Weapon_Shield") || matchKey("Equip_Armor_Shield") ||
                matchWord("Shield") || matchWord("Targe") || matchWord("Buckler") || matchWord("Pavise") || matchWord("Aegis"))
            {
                return "Shields";
            }

            // 30. RANGED WEAPONS (Bows, Crossbows, Muskets, Shotguns, Pistols, Cannons/Blasters, Flamespitters)
            bool isRanged = (
                matchKey("OneHandBow") || matchKey("OneHandMusket") || matchKey("OneHandCrossBow") ||
                matchKey("OneHandShotgun") || matchKey("OneHandPistol") || matchKey("OneHandCannon") ||
                matchKey("TwoHandCannon") || matchKey("Range_Weapon") || matchKey("OneHandRange") ||
                matchKey("MarniMusket") || matchKey("WarRobot_Cannon") || matchKey("FlameThrower") ||
                matchKey("IceThrower") || matchKey("LightningThrower") || matchKey("WarRobot_FlameThrower") ||
                matchKey("WarRobot_Gatling") || matchKey("WarRobot_Laser") ||
                matchWord("Bow") || matchWord("Crossbow") || matchWord("Musket") || matchWord("Pistol") ||
                matchWord("Shotgun") || matchWord("Cannon") || matchWord("Rifle") || matchWord("Blaster") ||
                matchWord("Arbalest") || matchWord("Slingshot") || matchWord("Flamespitter") ||
                matchWord("Frostspitter") || matchWord("Boltspitter")
            );
            if (isRanged)
            {
                if (!matchKey("TwoHandSpear") && !matchKey("musket_Flag") && !matchWord("Spear") && !matchWord("Pike"))
                {
                    return "Ranged Weapons";
                }
            }

            // 31. TWO-HANDED WEAPONS (Greatswords, Giant Hammers, Spears, Halberds, Lances, Polearms, Banner Pikes)
            if (matchKey("TwoHand") || matchKey("musket_Flag") || matchKey("demenissnobility_Flag") ||
                matchWord("Greatsword") || matchWord("GreatSword") || matchWord("GiantHammer") || matchWord("GreatHammer") ||
                matchWord("Spear") || matchWord("Lance") || matchWord("Polearm") || matchWord("Halberd") || matchWord("Glaive") ||
                matchWord("Greataxe") || matchWord("BattleAxe") || matchWord("Scythe") || matchWord("Claymore") || matchWord("Sledge") || matchWord("Pike") ||
                matchWord("Staff") || matchWord("Banner"))
            {
                return "Two-Handed Weapons";
            }

            // 32. DAGGERS
            if (matchKey("OneHandDagger") || matchKey("OneHand_Dagger") || matchWord("Dagger") || matchWord("Dirk"))
                return "Daggers";

            // 33. ONE-HANDED WEAPONS (Swords, Maces, Axes, Rapiers, Fists)
            if (((matchKey("OneHandSword") || matchKey("OneHandMace") || matchKey("OneHandAxe") || matchKey("OneHandRapier") ||
                  matchKey("Muscan_Ghost_Fist") || matchKey("WarRobot_Fist") || matchKey("PriestWand") ||
                  matchWord("Sword") || matchWord("Mace") || matchWord("Axe") || matchWord("Rapier") ||
                  matchWord("Hwando") || matchWord("Blade") || matchWord("Cutlass") || matchWord("Sabre") || matchWord("Scimitar") ||
                  matchWord("Wand") || matchWord("Hammer") || matchWord("Katana") || matchWord("Gladius") || matchWord("Flail") || matchWord("Morningstar") ||
                  (matchKey("OneHand") && !matchKey("Shield") && !matchKey("Dagger") && !matchKey("Bow") && !matchKey("Musket") &&
                   !matchKey("Pistol") && !matchKey("Shotgun") && !matchKey("Cannon") && !matchKey("Crossbow") && !matchKey("Range"))) &&
                 !matchWord("Pickaxe") && !matchKey("Hammer_Craft") && !matchWord("Saw")))
            {
                return "One-Handed Weapons";
            }

            // 34. Helmets
            if (matchKey("Fabric_Helm") || matchKey("Leather_Helm") || matchKey("PlateArmor_Helm") || matchKey("Player_Helm") ||
                matchWord("Helm") || matchWord("Helmet") || matchWord("Hat") || matchWord("Cap") || matchWord("Crown") ||
                matchWord("Hood") || matchWord("Tiara") || matchWord("Circlet") || matchWord("Visor") || matchWord("Headgear") ||
                matchWord("Turban") || matchWord("Bonnet"))
                return "Helmets";

            // 35. Cloaks
            if (matchKey("Player_Cloak") || matchKey("Leather_Cloak") || matchKey("Fabric_Cloak") ||
                matchWord("Cloak") || matchWord("Cape") || matchWord("Mantle") || matchWord("Shawl") || matchWord("Poncho") || matchWord("Scarf"))
                return "Cloaks";

            // 36. Gloves
            if (matchKey("Player_Gloves") || matchKey("Fabric_Gloves") || matchKey("Leather_Gloves") || matchKey("PlateArmor_Gloves") ||
                matchWord("Glove") || matchWord("Gloves") || matchWord("Gauntlet") || matchWord("Bracer") || matchWord("Vambrace") ||
                matchWord("Mitt") || matchWord("Cuff"))
                return "Gloves";

            // 37. Boots
            if (matchKey("Player_Boots") || matchKey("Fabric_Boots") || matchKey("Leather_Boots") || matchKey("PlateArmor_Boots") ||
                matchWord("Boot") || matchWord("Boots") || matchWord("Shoe") || matchWord("Shoes") || matchWord("Greave") ||
                matchWord("Sabaton") || matchWord("Sandal") || matchWord("Slipper"))
                return "Boots";

            // 38. Body Armor
            if (matchKey("Player_Armor") || matchKey("Cloth_Armor") || matchKey("Leather_Armor") || matchKey("PlateArmor_Armor") ||
                matchKey("Fabric_Armor") || matchKey("ChainMail_Armor") || matchKey("WarRobot_Body") ||
                matchWord("Armor") || matchWord("Cuirass") || matchWord("Breastplate") || matchWord("Hauberk") ||
                matchWord("Doublet") || matchWord("Tunic") || matchWord("Robe") || matchWord("Brigandine") ||
                matchWord("Gambeson") || matchWord("Attire") || matchWord("Outfit") || matchWord("Costume") ||
                matchWord("Garment") || matchWord("Corset") || matchWord("Jerkin") || matchWord("Surcoat") ||
                matchWord("Tabard") || matchWord("Coat") || matchWord("Vest") || matchWord("Shirt") ||
                matchWord("Dress") || matchWord("Trousers") || matchWord("Pants") || matchWord("Plating"))
                return "Armor";

            // 39. Necklaces
            if (matchKey("Accessory_Necklace") || matchKey("Accessory_Bracelet") || matchKey("TestNeck") ||
                matchWord("Necklace") || matchWord("Amulet") || matchWord("Pendant") || matchWord("Choker") || matchWord("Locket") ||
                matchWord("Talisman") || matchWord("Collar") || matchWord("Bracelet") || matchWord("Bangle") || matchWord("Wristband"))
                return "Necklaces";

            // 40. Earrings
            if (matchKey("Accessory_Earring") || matchWord("Earring") || matchWord("Earrings"))
                return "Equip Accessory Earring";

            // 41. Glasses
            if (matchKey("Accessory_Glasses") || matchWord("Glasses") || matchWord("Monocle") || matchWord("Goggle") ||
                matchWord("Eyepatch") || matchWord("Spectacle"))
                return "Glasses";

            // 42. Masks
            if (matchKey("Accessory_Mask") || matchWord("Mask") || matchWord("Veil") || matchWord("Blindfold") || matchWord("Visage"))
                return "Masks";

            // 43. Rings
            if ((matchKey("Accessory_Ring") || matchWord("Ring") || matchWord("Signet") || matchWord("Band")) &&
                !matchWord("Bandit") && !matchWord("Bandana") && !matchWord("Ringleader") && !matchWord("Offering") &&
                !matchWord("Spring") && !matchWord("String") && !matchWord("Bearing"))
                return "Rings";

            // 44. Horse Food
            if (matchKey("HorseFeed") || matchKey("Food_Horse") ||
                (matchWord("Horse") && (matchWord("Food") || matchWord("Carrot") || matchWord("Fodder") || matchWord("Feed") || matchWord("Hay"))))
                return "Horse Food";

            // 45. Potions & Recovery Consumables
            if (matchKey("Immediate_SubLevel") || matchKey("RevivalItem") ||
                matchWord("Potion") || matchWord("Elixir") || matchWord("Tonic") || matchWord("Flask") || matchWord("Remedy") ||
                matchWord("Draught") || matchWord("Brew") || matchWord("Vial") || matchWord("Salve") || matchWord("Ointment") ||
                matchWord("Balm") || matchWord("Pill") || matchWord("Amplification"))
                return "Potions";

            // 46. Medical Materials
            if (matchKey("Metarial_Medical") || matchWord("Medical") || matchWord("Medicine") || matchWord("Drug") || matchKey("Herb_Tea") ||
                matchWord("Gallbladder") || matchWord("Bile") || matchWord("Venom") || matchWord("Poison") || matchWord("Acid"))
                return "Metarial Medical";

            // 47. Korean Food (Cooked dishes)
            if (matchKey("KoreaFood") || matchKey("Freshly_Grilled_") || matchKey("Grilled_") || matchKey("Fruit_Porridge") ||
                matchKey("Haemuljjim") || matchKey("Japchae") || matchKey("Kimbap") || matchKey("Nureumjeok") ||
                matchKey("Pan_fried_") || matchKey("Jerky") ||
                matchWord("Korea") || matchWord("Soup") || matchWord("Meal") || matchWord("Stew") || matchWord("Roast") || matchWord("Dish") ||
                matchWord("Cook") || matchWord("Bread") || matchWord("Pie") || matchWord("Cake") || matchWord("Wine") || matchWord("Tea") ||
                matchWord("Beer") || matchWord("Juice") || matchWord("Ale") || matchWord("Liquor") || matchWord("Coffee") ||
                matchWord("Sausage") || matchWord("Bacon") || matchWord("Pork") || matchWord("Beef") || matchWord("Chicken") ||
                matchWord("Poultry") || matchWord("Ration") || matchWord("Pincers") || matchWord("Seafood") ||
                matchWord("Punch") || matchWord("Skewers") || matchWord("Roll") || matchWord("Jerky") ||
                (matchWord("Food") && !matchWord("Material")))
                return "Korean Food";

            // 48. Food Materials (Raw harvest, herbs, produce, ingredients)
            if (matchKey("Material_Food") || matchKey("Rare_Collect_") ||
                matchKey("Chickadee") || matchKey("Condola") || matchKey("Croton_") || matchKey("Desert_Watermelon") ||
                matchKey("Figs") || matchKey("Glow_Fruit") || matchKey("GuardianTree_Pear") || matchKey("Haasam") ||
                matchKey("HoneyComb") || matchKey("Lavender_") || matchKey("Navet") || matchKey("Oleander") ||
                matchKey("Possesion_Insam") || matchKey("Rasberry") || matchKey("Redbeet") || matchKey("Rosemary_") ||
                matchKey("SnapDragon") || matchKey("Wild_Insam") || matchKey("peas") ||
                matchWord("Ingredient") || matchWord("Crop") || matchWord("Vegetable") || matchWord("Grain") || matchWord("Wheat") ||
                matchWord("Flour") || matchWord("Apple") || matchWord("Egg") || matchWord("Flax") || matchWord("Ama") || matchWord("Bean") ||
                matchWord("Berry") || matchWord("Mushroom") || matchWord("Fungus") || matchWord("Fungi") || matchWord("Honey") ||
                matchWord("Sugar") || matchWord("Salt") || matchWord("Oil") || matchWord("Milk") || matchWord("Butter") || matchWord("Onion") ||
                matchWord("Garlic") || matchWord("Potato") || matchWord("Carrot") || matchWord("Corn") || matchWord("Rice") || matchWord("Water") ||
                matchWord("Lemon") || matchWord("Grape") || matchWord("Herb") || matchWord("Plant") || matchWord("Flower") || matchWord("Seed") ||
                matchWord("Root") || matchWord("Leaf") || matchWord("Nut") || matchWord("Stalk") || matchWord("Fish") || matchWord("Meat") ||
                matchWord("Seaweed") || matchWord("Clam") || matchWord("Algae") || matchWord("Melon") || matchWord("Fig") ||
                matchWord("Lavender") || matchWord("Rosemary") || matchWord("Ginseng") || matchWord("Raspberry") || matchWord("Beet") ||
                matchWord("Peas") || matchWord("Turnip") || matchWord("Beehive") || matchWord("Cacao") || matchWord("Chocolate"))
                return "Food Materials";

            // 49. Housing
            if (matchKey("Housing") || matchKey("House_Seed") || matchKey("Furniture_Seed") || matchKey("FarmSlot_Expansion"))
                return "Housing";

            // 50. Currency
            if (matchKey("Money_") || matchKey("Contribution_") ||
                matchWord("Money") || matchWord("Coin") || matchWord("Silver") || matchWord("Gold") || matchWord("Copper") ||
                matchWord("Cash") || matchWord("Bill") || matchWord("Currency") || matchWord("Credit") || matchWord("Tribute") ||
                matchWord("Contribution") || matchWord("Price") || matchWord("Wallet") || matchWord("Funds"))
                return "Currency";

            // 51. Metarial Object (Raw crafting materials, ores, minerals, monster drops, parts, coupon, dye)
            if (matchKey("Material_") || matchKey("Item_Material_") || matchKey("Metarial_") ||
                matchKey("BlueStone") || matchKey("GreenStone") || matchKey("RedStone") || matchKey("CharacterCustomize") ||
                matchKey("Small_Mechanical_Powerplant") || matchKey("Spider_Web") || matchKey("Item_ETC_CooltimeReduce") ||
                matchWord("Ore") || matchWord("Ingot") || matchWord("Wood") || matchWord("Timber") || matchWord("Lumber") || matchWord("Log") ||
                matchWord("Plank") || matchWord("Branch") || matchWord("Leather") || matchWord("Hide") || matchWord("Pelt") || matchWord("Fur") ||
                matchWord("Skin") || matchWord("Cloth") || matchWord("Silk") || matchWord("Fabric") || matchWord("Thread") || matchWord("Fiber") ||
                matchWord("Stone") || matchWord("Rock") || matchWord("Gem") || matchWord("Jewel") || matchWord("Diamond") || matchWord("Ruby") ||
                matchWord("Sapphire") || matchWord("Emerald") || matchWord("Topaz") || matchWord("Amber") || matchWord("Pearl") || matchWord("Fragment") ||
                matchWord("Shard") || matchWord("Dust") || matchWord("Powder") || matchWord("Alchemy") || matchWord("Refine") || matchWord("Material") ||
                matchWord("Mat") || matchWord("Craft") || matchWord("Component") || matchWord("Essence") || matchWord("Extract") || matchWord("Mineral") ||
                matchWord("Iron") || matchWord("Copper") || matchWord("Steel") || matchWord("Coal") || matchWord("Crystal") || matchWord("Scale") ||
                matchWord("Bone") || matchWord("Horn") || matchWord("Claw") || matchWord("Fang") || matchWord("Feather") || matchWord("Cell") ||
                matchWord("Fossil") || matchWord("Shell") || matchWord("Resin") || matchWord("Sap") || matchWord("Wool") || matchWord("Bar") ||
                matchWord("Chunk") || matchWord("Fluid") || matchWord("Eye") || matchWord("Heart") || matchWord("Liver") || matchWord("Blood") ||
                matchWord("Tail") || matchWord("Wing") || matchWord("Beak") || matchWord("Carapace") || matchWord("Chitin") || matchWord("Yarn") ||
                matchWord("Clay") || matchWord("Sand") || matchWord("Glass") || matchWord("Metal") || matchWord("Alloy") || matchWord("Charcoal") ||
                matchWord("Ash") || matchWord("Sulfur") || matchWord("Mercury") || matchWord("Sphere") || matchWord("Cog") || matchWord("Gear") ||
                matchWord("Spring") || matchWord("Screw") || matchWord("Wire") || matchWord("Part") || matchWord("Core") || matchWord("Scrap") ||
                matchWord("Customize") || matchWord("Coupon") || matchWord("Appearance") || matchWord("Deaging") || matchWord("Aging") ||
                matchWord("Scar") || matchWord("Dye") || matchWord("Palette") || matchWord("Hair") || matchWord("Face") || matchWord("Tattoo") ||
                matchWord("Gunpowder") || matchWord("Battery") || matchWord("Azurite") || matchWord("Epidote") || matchWord("Bloodstone") ||
                matchWord("Brimstone") || matchWord("Rubber") || matchWord("Stalactite") || matchWord("Platinum"))
            {
                return "Metarial Object";
            }

            return "Uncategorised";
        }

        // --- Category Table Info & Icons (Matching 1.18.0.2 Exactly, 100% verified in pak 12) ---
        struct CatInfoDef {
            const char* name;
            const char* icon;
            uint16_t order;
        };

        static constexpr CatInfoDef kCatInfoTable[] = {
            { "One-Handed Weapons",           "ItemIcon_ItemGroup_Equip_Weapon_OneHand",             1100 },
            { "Shields",                      "ItemIcon_ItemGroup_Equip_Weapon_Shield",              1150 },
            { "Two-Handed Weapons",           "ItemIcon_ItemGroup_twohand_weapon",                   1200 },
            { "Ranged Weapons",               "ItemIcon_ItemGroup_Equip_Weapon_Range",               1300 },
            { "Daggers",                      "ItemIcon_ItemGroup_Equip_Weapon_OneHandDagger",       1400 },
            { "Helmets",                      "ItemIcon_ItemGroup_Equip_Armor_Player_Helm",          1500 },
            { "Armor",                        "ItemIcon_ItemGroup_Equip_Armor_Player_Armor",         1600 },
            { "Cloaks",                       "ItemIcon_ItemGroup_Equip_Armor_Player_Cloak",         1700 },
            { "Gloves",                       "ItemIcon_ItemGroup_Equip_Armor_Player_Gloves",        1800 },
            { "Boots",                        "ItemIcon_ItemGroup_Equip_Armor_Player_Boots",         1900 },
            { "Necklaces",                    "ItemIcon_ItemGroup_Equip_Accessory_Necklace",         2000 },
            { "Equip Accessory Earring",      "ItemIcon_ItemGroup_Equip_Accessory_Earring",          2100 },
            { "Rings",                        "ItemIcon_ItemGroup_Equip_Accessory_Ring",             2200 },
            { "Glasses",                      "ItemIcon_ItemGroup_Equip_Accessory_Glasses",          2300 },
            { "Masks",                        "ItemIcon_ItemGroup_Equip_Accessory_Mask",             2400 },
            { "Backpacks",                    "ItemIcon_ItemGroup_Equip_BackPack",                   2500 },
            { "Riding Gear",                  "ItemIcon_ItemGroup_Equip_Horse_Armor",                2600 },
            { "Pet Armor",                    "ItemIcon_ItemGroup_Equip_Pet_Armor",                  2700 },
            { "Special Vehicles",             "ItemIcon_ItemGroup_Vehicle_Special",                  2800 },
            { "Korean Food",                  "ItemIcon_ItemGroup_dish",                             3100 },
            { "Potions",                      "ItemIcon_ItemGroup_Potion",                           3200 },
            { "Horse Food",                   "ItemIcon_ItemGroup_Food_Horse",                       3300 },
            { "Food Materials",               "ItemIcon_ItemGroup_Material_Food",                    3400 },
            { "Medical Materials",            "ItemIcon_ItemGroup_Metarial_Medical_Poison",          4100 },
            { "Metarial Medical",             "ItemIcon_ItemGroup_Metarial_Medical_Poison",          4100 },
            { "Objects",                      "ItemIcon_ItemGroup_Metarial_Object",                  4200 },
            { "Metarial Object",              "ItemIcon_ItemGroup_Metarial_Object",                  4200 },
            { "Books",                        "ItemIcon_ItemGroup_ETC_Book",                         5100 },
            { "Recipe Books",                 "ItemIcon_ItemGroup_ETC_Book_Recipe",                  5200 },
            { "Crafting Recipes",             "ItemIcon_ItemGroup_ETC_Craft_Recipe",                 5300 },
            { "Treasure Maps",                "ItemIcon_ItemGroup_ETC_TreasureMap",                  5400 },
            { "Documents",                    "ItemIcon_ItemGroup_ETC_Document",                     5500 },
            { "Wall Documents",               "ItemIcon_ItemGroup_ETC_Document_WallPaper",           5600 },
            { "Wanted Posters",               "ItemIcon_ItemGroup_ETC_Document_Wanted",              5700 },
            { "Tools",                        "ItemIcon_ItemGroup_Equip_Tool",                       6100 },
            { "Currency",                     "ItemIcon_ItemGroup_Money",                            6200 },
            { "Quest Memories",               "ItemIcon_ItemGroup_ETC_Quest_Memory",                 6300 },
            { "Special Boss Quest Equipment", "ItemIcon_ItemGroup_ETC_Quest_Equip_Special_Boss",     6400 },
            { "Keys",                         "ItemIcon_ItemGroup_ETC_Key",                          6500 },
            { "Sealed Artifacts",             "ItemIcon_ItemGroup_sealed_artifact",                  6600 },
            { "Controls",                     "ItemIcon_ItemGroup_control",                          6700 },
            { "Abyss Gear",                   "ItemIcon_ItemGroup_abyss",                            6800 },
            { "Ammunition",                   "ItemIcon_ItemGroup_Ammo",                             6900 },
            { "Housing",                      "ItemIcon_ItemGroup_seed",                             7100 },
            { "Bags",                         "ItemIcon_ItemGroup_bag",                              7200 },
            { "Collection",                   "ItemIcon_ItemGroup_collection",                       7300 },
            { "Kuku Pot (All)",               "ItemIcon_ItemGroup_kuku_item",                        7400 },
            { "Kuku Pot",                     "ItemIcon_ItemGroup_kuku_pot",                         7500 },
            { "Lures",                        "ItemIcon_ItemGroup_ETC_Lure",                         7600 },
            { "Unpacked Trade Goods",         "ItemIcon_ItemGroup_trade_unpack",                     8100 },
            { "Animal Items",                 "ItemIcon_ItemGroup_animal",                           8200 },
            { "Trade Goods",                  "ItemIcon_ItemGroup_goods",                            8300 },
            { "Packed Trade Goods",           "ItemIcon_ItemGroup_trade_packed",                     8400 },
            { "Uncategorised",                "ItemIcon_ItemGroup_special_unknown",                  9999 },
        };

        bool GetCategoryInfoByName(const char* name, uint16_t* outOrder, char* outIcon, size_t iconSize)
        {
            if (!name) return false;
            for (const auto& cat : kCatInfoTable)
            {
                if (_stricmp(cat.name, name) == 0)
                {
                    if (outOrder) *outOrder = cat.order;
                    if (outIcon && iconSize > 0) snprintf(outIcon, iconSize, "%s", cat.icon);
                    return true;
                }
            }
            if (outOrder) *outOrder = 9999;
            if (outIcon && iconSize > 0) snprintf(outIcon, iconSize, "ItemIcon_ItemGroup_special_unknown");
            return false;
        }

        // --- The game's own icons (see offsets.h) ----------------------------
        // An icon is named, not pathed: a u16 row in `stringinfo` whose _buffer
        // holds the sprite name ("ItemIcon_Prefab_cd_phm_02_sword_0039"). The
        // UI turns that into a file. This replaced a 6258-entry generated table
        // joined from community TSV dumps - same reason the name table went:
        // the game already knows, and its answer never goes stale.
        bool IconNameForRow(uint16_t row, char* out, size_t n)
        {
            if (row == kIconPath_None) return false;
            uintptr_t def = 0;
            if (!DefForRow(g_strTableGlobal, row, &def)) return false;
            if (!StringField(def + kOff_StrDef_Buffer, out, n)) return false;
            return out[0] != 0;
        }

        // An item's icon: the first entry of _itemIconList. Later entries are
        // conditional variants (gimmick state / sealed / usable); entry 0 is
        // the plain one the inventory draws.
        // TU 2.04.05+: ItemDef re-layouts have moved the icon list before
        // (BucketType went 0x428 -> 0x240). When the pinned offset yields
        // nothing, probe nearby vector-shaped fields and accept the first
        // whose entry 0 resolves to an icon-ish stringinfo name. Resolved
        // once per session and cached.
        std::atomic<uintptr_t> g_iconListOffset{ 0 }; // 0 = not probed yet

        bool ProbeIconListAt(uintptr_t def, uintptr_t off, char* out, size_t n)
        {
            uintptr_t list = 0;
            uint32_t  count = 0;
            if (!ReadPtr(def + off + kOff_Vec_Data, &list)) return false;
            if (!Read32(def + off + kOff_Vec_Count, &count)) return false;
            if (list < kMinPointer || count == 0 || count > 64) return false;
            uint16_t row = 0;
            if (!Read16(list + kOff_IconData_Path, &row)) return false;
            if (!IconNameForRow(row, out, n)) return false;
            // must look like an icon sprite, not an arbitrary string
            return _strnicmp(out, "itemicon", 8) == 0;
        }

        bool IconForType(uint16_t typeId, char* out, size_t n)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false;
            if (ModernInfo()) return ProbeIconListAt(def, kOff_ItemDef_Icons_TU207, out, n);

            // 1) pinned offset, or the offset a previous probe discovered
            uintptr_t off = g_iconListOffset.load(std::memory_order_acquire);
            if (!off) off = kOff_ItemDef_Icons;
            if (ProbeIconListAt(def, off, out, n)) return true;

            // 2) adaptive probe (once per session, on the first failure)
            if (g_iconListOffset.load(std::memory_order_acquire) == 0)
            {
                static constexpr uintptr_t kCandidates[] = {
                    0x0F8, 0x100, 0x108, 0x110, 0x118, 0x120, 0x128,
                    0x130, 0x138, 0x140, 0x148, 0x150, 0x158, 0x160,
                };
                for (const uintptr_t cand : kCandidates)
                {
                    char probe[96]{};
                    if (ProbeIconListAt(def, cand, probe, sizeof(probe)))
                    {
                        g_iconListOffset.store(cand, std::memory_order_release);
                        LOG_OK("inventory: item icon list re-located to def+0x%llx (was 0x%llx) - probe hit '%s'.",
                               static_cast<unsigned long long>(cand),
                               static_cast<unsigned long long>(kOff_ItemDef_Icons), probe);
                        memcpy(out, probe, n > sizeof(probe) ? sizeof(probe) : n);
                        return true;
                    }
                }
                // no candidate anywhere - pin the pinned offset so we don't
                // re-probe every call; icons on this TU resolve differently.
                g_iconListOffset.store(kOff_ItemDef_Icons, std::memory_order_release);
                // Diagnose the chain: is stringinfo itself readable?
                {
                    uintptr_t sdef = 0;
                    const bool strinfoOk = DefForRow(g_strTableGlobal, 0, &sdef) && sdef >= kMinPointer;
                    char sname[96]{};
                    const bool snameOk = strinfoOk && StringField(sdef + kOff_StrDef_Buffer, sname, sizeof(sname));
                    LOG_INFO("inventory: icon probe failed - stringinfo readable=%d row0name='%s' (empty name => stringinfo layout moved, not the icon vector).",
                             strinfoOk ? 1 : 0, sname);
                }
            }
            return false;
        }

        // A category's icon, from the same table via ItemGroupInfo._iconPath.
        // Only the displayed categories carry one; leaf groups store the
        // no-icon sentinel, which IconNameForRow rejects.
        //
        // Some displayed categories store the sentinel too, but only because the
        // sprite they want was never added to stringinfo - the .dds itself ships
        // ("Packaged Trade Goods"). For those, derive the name from the group's
        // own _stringKey; see the convention in offsets.h. A derived name that
        // isn't shipped just misses in DrawItemIcon and draws blank, which is
        // what the row does today anyway.
        bool IconForGroup(uint16_t groupRow, char* out, size_t n)
        {
            uintptr_t grp = 0;
            if (!DefForRow(g_grpTableGlobal, groupRow, &grp)) return false;
            uint16_t row = 0;
            if (Read16(grp + (ModernInfo() ? kOff_GrpDef_Icon_TU207 : kOff_GrpDef_Icon), &row) && IconNameForRow(row, out, n))
                return true;
            if (ModernInfo()) return false; // modern row+0 is a numeric key, not an authored string

            char key[160];
            if (!StringField(grp + kOff_GrpDef_Key, key, sizeof(key))) return false;
            const size_t pfx = strlen(kGrpKey_SubCatPrefix);
            if (_strnicmp(key, kGrpKey_SubCatPrefix, pfx) != 0 || !key[pfx]) return false;
            snprintf(out, n, "%s%s", kIconPrefix_ItemGroup, key + pfx);
            return true;
        }

        uint8_t TierOfType(uint16_t typeId)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def)) return 0;
            uint8_t tier = 0;
            return Read8(def + (ModernInfo() ? kOff_ItemDef_Tier_TU207 : kOff_ItemDef_Tier), &tier) ? tier : 0;
        }

        // --- Display categories ---------------------------------------------
        // Both the grouping AND the labels are the game's own: the category is
        // the item's ItemGroupInfo row that the inventory displays, and its
        // name is that row's localised _groupName - the exact text and order
        // the game's own tabs use ("Ranged Weapon", "Elixir", "Crafting and
        // Refinement Material"). Nothing here is hardcoded, so it follows game
        // updates and the player's language for free. See offsets.h.

        void CleanItemName(char* name, size_t n)
        {
            struct Rename { const char* from; const char* to; };
            static constexpr Rename exact[] = {
                { "Ziane Diary", "Jian's Journal" },
                { "Ziane_Diary", "Jian's Journal" },
                { "Ziane One Hand Sword", "Jian's One-Handed Sword" },
                { "Ziane_One_Hand_Sword", "Jian's One-Handed Sword" },
                { "Visione Chip Ziane Tomb", "Vision Chip - Jian's Tomb" },
            };
            for (const Rename& r : exact)
            {
                if (_stricmp(name, r.from) == 0)
                {
                    snprintf(name, n, "%s", r.to);
                    return;
                }
            }

            // Replace leading "Ziane " with "Jian's "
            if (_strnicmp(name, "Ziane ", 6) == 0)
            {
                char rest[64];
                snprintf(rest, sizeof(rest), "%s", name + 6);
                snprintf(name, n, "Jian's %s", rest);
            }
        }

        // Turn an engine key into a readable label: check official in-game
        // name mappings first, else fallback to '_' -> ' ' and space insertion
        // at lowercase/digit -> uppercase boundaries ("OneHandSword" ->
        // "One Hand Sword", "Money_Copper" -> "Money Copper").
        void Prettify(const char* key, char* out, size_t n)
        {
            if (!key || !out || n == 0) return;
            const char* resolved = ResolveItemDisplayName(key);
            if (resolved && resolved[0] != '\0')
            {
                snprintf(out, n, "%s", resolved);
                CleanItemName(out, n);
                return;
            }

            size_t o = 0;
            for (size_t i = 0; key[i] && o < n - 1; ++i)
            {
                const char c = key[i];
                if (c == '_') { if (o && out[o - 1] != ' ') out[o++] = ' '; continue; }
                const char prev = key[i ? i - 1 : 0];
                if (i && o < n - 1 &&
                    (islower(static_cast<unsigned char>(prev)) || isdigit(static_cast<unsigned char>(prev))) &&
                    isupper(static_cast<unsigned char>(c)))
                    out[o++] = ' ';
                if (o < n - 1) out[o++] = c;
            }
            out[o] = 0;
            if (o == 0) snprintf(out, n, "%s", key);
            CleanItemName(out, n);
        }

        // --- Storage presentation: order, and names the game cannot give us ---
        // The only hardcoded display text in this file, and only where the game
        // leaves us no choice: several storages share the localised name
        // "Inventory" (see kOff_InvDef_Name), so the game's own text cannot tell
        // them apart in one flat list. Keyed on the ENGINE key, which is stable
        // across patches and languages - never on the type number, whose
        // meaning we deliberately do not assume (see offsets.h).
        //
        // `name` is deliberately null wherever the game's own name is already
        // unique and correct: Storage, Wardrobe, Bank and Kuku Pot come back
        // right, so they keep the game's text and stay localised. Only the ones
        // the game calls "Inventory" need us to name them.
        //
        // Order is this table's order. Storages not listed (the housing chests,
        // a pet, a wagon) are not an error: they keep the game's own name and
        // sort after these. Both warehouse keys are listed because only one of
        // them is ever present, so either takes the same slot.
        struct StorageStyle { const char* key; const char* name; };
        constexpr StorageStyle kStorageStyle[] = {
            { "Character",          "Inventory"   },
            { "Quest",              "Quest Items" },
            { "Kuku",               nullptr       }, // the game says "Kuku Pot"
            { "BirdFeed",           nullptr       }, // the game says "Bird Feeder"
            { "WareHouse",          nullptr       }, // the game says "Storage"
            { "CampWareHouse",      nullptr       },
            { "Housing_Dresser",    nullptr       }, // the game says "Wardrobe"
            { "Bank",               nullptr       }, // the game says "Bank"
            { "Money",              "Camp"        }, // camp currency: food, timber, contribution
            { "InvisibleInventory", "Invisible"   },
        };
        constexpr int kStorageStyleCount =
            static_cast<int>(sizeof(kStorageStyle) / sizeof(kStorageStyle[0]));

        // Display rank: unlisted storages sort after every listed one.
        int StorageRank(const char* key)
        {
            for (int i = 0; i < kStorageStyleCount; ++i)
                if (_stricmp(kStorageStyle[i].key, key) == 0) return i;
            return kStorageStyleCount;
        }

        // Our name for a storage, or null to use the game's.
        const char* StorageStyleName(const char* key)
        {
            for (const auto& s : kStorageStyle)
                if (_stricmp(s.key, key) == 0) return s.name;
            return nullptr;
        }

        // --- The game's own storages -----------------------------------------
        // A bucket's type is an InventoryInfo row key, so naming a storage is
        // the same pointer walk as naming an item - just a different table.

        // The localised name ("Private Storage"), or false if the table or the
        // text did not resolve. Callers fall back to the engine key.
        bool StorageNameForType(uint16_t type, char* out, size_t n)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_invTableGlobal, type, &def)) return false;
            return LocString(def + kOff_InvDef_Name, out, n);
        }

        // The engine key ("WareHouse"), which every row has.
        bool StorageKeyForType(uint16_t type, char* out, size_t n)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_invTableGlobal, type, &def)) return false;
            if (!out || !n) return false;
            if (ModernInfo())
            {
                // Inventory descriptor virtual publisher 141D3FA70 publishes
                // this exact table to 1470A7090. Its name-map loader at
                // 141D40188/19F compares node+10 as u16, not Item's u32.
                uintptr_t table = 0, nodes = 0;
                uint32_t count = 0;
                uint16_t key = 0;
                if (!Read16(def, &key) || !ReadPtr(g_invTableGlobal, &table) ||
                    !Read32(table + 0x3C, &count) || count > 4096 ||
                    !ReadPtr(table + 0x50, &nodes)) return false;
                for (uint32_t i = 0; i < count; ++i)
                {
                    uintptr_t node = 0, object = 0, text = 0;
                    uint16_t actual = 0;
                    if (!ReadPtr(nodes + size_t{i} * 8, &node) || !node ||
                        !Read16(node + 0x10, &actual) || actual != key) continue;
                    if (!ReadPtr(node + 8, &object) || !ReadPtr(object, &text) ||
                        !ReadCString(text, out, n)) return false;
                    uintptr_t current = 0;
                    uint32_t currentCount = 0;
                    return ReadPtr(table + 0x50, &current) && current == nodes &&
                        Read32(table + 0x3C, &currentCount) && currentCount == count;
                }
                return false;
            }
            return StringField(def + kOff_InvDef_Key, out, n);
        }

        // Always read DIRECTLY from the live table - never from a cache.
        // The table must NOT be mutated by the slot-size feature (see
        // ApplySlotCapToHolder / XeTrinityz-reference/src/game/inventory.cpp).
        bool StorageSlotsForType(uint16_t type, uint16_t* def_, uint16_t* max_)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_invTableGlobal, type, &def)) return false;
            return Read16(def + InventoryDefaultOffset(), def_) &&
                   Read16(def + InventoryMaxOffset(), max_);
        }

        // --- Grouped snapshot (render thread only) --------------------------
        // Storage -> category -> item. Both outer levels are rebuilt each
        // refresh from what is actually present, so they reflect what you own
        // and never show an empty storage or tab.
        // icon[] is generous on purpose: the sprite names run long (the worst
        // shipped one is 71 chars), and a truncated name silently misses its
        // file rather than failing loudly.
        struct Item { uintptr_t slot; uint16_t typeId; int64_t qty; char name[64];
                      char key[64]; char icon[96]; uint32_t bucketIdx; uint16_t slotIdx;
                      Category cat; uint8_t tier; };
        struct Group { Category cat; char label[48]; char tab[32]; char icon[96];
                       std::vector<Item> items; };
        struct Storage { uint16_t type; char name[96]; char key[48]; int rank;
                         uint16_t defSlots; uint16_t maxSlots; bool haveSlots;
                         uint16_t usedSlots; uint16_t bucketCap;
                         bool gameNamed; std::vector<Group> groups; };

        void DescribeGroup(Group& group, const Item& item, const char* label)
        {
            group.cat = item.cat;
            snprintf(group.label, sizeof(group.label), "%s", label);
            if (!ModernInfo())
            {
                GetCategoryInfoByName(label, &group.cat.order, group.icon, sizeof(group.icon));
                return;
            }
            if (item.cat.tabRow != UINT16_MAX)
                GroupName(item.cat.tabRow, group.tab, sizeof(group.tab));
            uintptr_t definition = 0;
            uint16_t icon = UINT16_MAX;
            if (DefForRow(g_grpTableGlobal, item.cat.row, &definition) &&
                Read16(definition + kOff_GrpDef_Icon_TU207, &icon))
                IconNameForRow(icon, group.icon, sizeof(group.icon));
        }

        bool SameGroup(const Group& group, const Item& item, const char* label)
        {
            return ModernInfo() ? group.cat.row == item.cat.row && group.cat.tabRow == item.cat.tabRow : _stricmp(group.label, label) == 0;
        }

        bool GroupBefore(const Group& a, const Group& b)
        {
            if (a.cat.tabOrder != b.cat.tabOrder) return a.cat.tabOrder < b.cat.tabOrder;
            if (a.cat.order != b.cat.order) return a.cat.order < b.cat.order;
            if (a.cat.row == b.cat.row) return _stricmp(a.label, b.label) < 0;
            return a.cat.row < b.cat.row;
        }
        std::vector<Storage> g_storages;
        ULONGLONG g_lastRefresh = 0;

        thread_local char t_catNameBuf[128]{};

        const char* GetItemCategoryLabel(const Item& it)
        {
            if (ModernInfo() && it.cat.row != kNoCategory.row &&
                GroupName(it.cat.row, t_catNameBuf, sizeof(t_catNameBuf))) return t_catNameBuf;
            if (ModernInfo()) return "Uncategorised";
            // 1. First deduce the category using our comprehensive, authenticated 51-category classifier
            const char* deduced = DeduceCategoryFromItem(it.key, it.name);
            if (deduced && strcmp(deduced, "Uncategorised") != 0)
            {
                return deduced;
            }

            // 2. Fallback: Validate engine group name against official category table to prevent corrupted strings
            if (it.cat.row != 0xFFFF && it.cat.row != kNoCategory.row)
            {
                char rawGrp[128]{};
                if (GroupName(it.cat.row, rawGrp, sizeof(rawGrp)) && rawGrp[0] != 0)
                {
                    uint16_t testOrder = 0;
                    if (GetCategoryInfoByName(rawGrp, &testOrder, nullptr, 0))
                    {
                        snprintf(t_catNameBuf, sizeof(t_catNameBuf), "%s", rawGrp);
                        return t_catNameBuf;
                    }
                }
            }

            return "Uncategorised";
        }

        // Bounds-checked accessors for the two outer levels - every public
        // getter goes through these rather than repeating the index checks.
        Storage* StorageAt(int st)
        {
            return (st >= 0 && st < static_cast<int>(g_storages.size())) ? &g_storages[st] : nullptr;
        }
        Group* GroupAt(int st, int cat)
        {
            Storage* s = StorageAt(st);
            if (!s || cat < 0 || cat >= static_cast<int>(s->groups.size())) return nullptr;
            return &s->groups[cat];
        }
        Item* ItemAt(int st, int cat, int idx)
        {
            Group* g = GroupAt(st, cat);
            if (!g || idx < 0 || idx >= static_cast<int>(g->items.size())) return nullptr;
            return &g->items[idx];
        }

        // --- Holder resolution ------------------------------------------------
        // A holder is trusted only if it exposes a structurally sane bucket
        // array - that check doubles as staleness detection after a reload.
        bool HolderLooksValid(uintptr_t holder)
        {
            if (holder < kMinPointer) return false;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return false;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount)) return false;
            return buckets >= kMinPointer && bcount > 0 && bcount <= 4096;
        }

        // A container's CURRENT holder: [[container+0x68]+0xB8], which is
        // GetInventoryHolder's own main path replicated as guarded reads, so the
        // render thread never calls into game code. Same walk for either realm -
        // the client and server containers are the same kind of object.
        uintptr_t HolderForContainer(uintptr_t container)
        {
            if (container < kMinPointer) return 0;
            if (HolderLooksValid(container)) return container;

            uintptr_t directH = 0;
            if (ReadPtr(container + kOff_Sub_Holder, &directH) && HolderLooksValid(directH))
                return directH;

            uintptr_t sub = 0, holder = 0;
            if (ReadPtr(container + kOff_Container_Sub, &sub) && sub >= kMinPointer)
            {
                if (HolderLooksValid(sub)) return sub;
                if (ReadPtr(sub + kOff_Sub_Holder, &holder) && HolderLooksValid(holder))
                    return holder;
            }
            return 0;
        }

        // Durable path: core global -> +0x30 -> +0x50 = container, then the
        // holder. Works from load; live-confirmed to resolve the same container
        // the hook captures.
        uintptr_t ResolveClientContainer();
        uintptr_t ResolveHolderByWalk()
        {
            const uintptr_t container = ResolveClientContainer();
            return container ? HolderForContainer(container) : 0;
        }

        // The client inventory CONTAINER (one step short of the holder): core
        // global -> +0x30 -> +0x50. Used to tell the client container apart
        // from the server one in the holder-insert hook.
        uintptr_t ResolveClientContainer()
        {
            // TU 2.04 moved the old mid+0x50 link; the container IS the controlled
            // client character, which the player code already resolves and validates.
            if (core::GetGameVersion().revision >= 3400)
                return Player::Ready() ? Player::GetControlledOwner() : 0;
            if (!g_coreGlobal) return 0;
            uintptr_t g = 0, mid = 0, container = 0;
            if (!ReadPtr(g_coreGlobal, &g) || g < kMinPointer) return 0;
            if (!ReadPtr(g + kOff_Global_Mid, &mid) || mid < kMinPointer) return 0;
            if (!ReadPtr(mid + kOff_Mid_Container, &container) || container < kMinPointer) return 0;
            return container;
        }

        uintptr_t CurrentHolder(); // defined below; used by ServerHolder()
        bool ApplySlotCapToHolder(uintptr_t holder, bool enable, uint16_t value);

        // Bucket count of a holder, or 0 if it does not read back sanely. Used
        // to tell our own server mirror apart from some other container that
        // also passes through commit (a merchant's stock, a loot pile).
        uint32_t HolderBucketCount(uintptr_t holder)
        {
            if (!HolderLooksValid(holder)) return 0;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount)) return 0;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return 0;
            return bcount;
        }

        // --- The client/server realm flag (see kTls_RealmFlag) ---------------
        // Deliberately NOT using mem::ReadPtr/Read8/Write8 here: those reject
        // every address below kMinPointer (0x10000000), and the TEB and the
        // engine's TLS block both live far below it - live-observed TEB
        // 0x246000, TLS block 0x1633060, flag 0x1633252. That range floor is a
        // game-heap sanity check and has no business being applied to thread
        // storage; assuming otherwise silently broke the same lookup once
        // already. These are guarded reads with no floor. The real safety check
        // is the flag validating as a bool - which is far stronger than any
        // address-range heuristic, and matters because we WRITE this byte.
        using NtQueryInformationThread_t = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
        NtQueryInformationThread_t oNtQueryInfoThread = nullptr;

        bool RawReadPtr(uintptr_t addr, uintptr_t* out)
        {
            if (!addr) return false;
            __try { *out = *reinterpret_cast<volatile uintptr_t*>(addr); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }
        bool RawRead8(uintptr_t addr, uint8_t* out)
        {
            if (!addr) return false;
            __try { *out = *reinterpret_cast<volatile uint8_t*>(addr); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        uintptr_t RealmGlobalsFlagAddr(uintptr_t heapFlag)
        {
            const uint16_t revision = core::GetGameVersion().revision;
            if (revision < 3400 || !heapFlag) return 0;
            const uintptr_t heapOffset = revision >= 4014 ? kTls_RealmHeap_TU207 : kTls_RealmHeap_TU204;
            const uintptr_t globalsOffset = revision >= 4014 ? kTls_RealmGlobals_TU207 : kTls_RealmGlobals_TU204;
            return heapFlag >= heapOffset ? heapFlag - heapOffset + globalsOffset : 0;
        }
        uintptr_t RealmHeapFlagAddr(uint8_t* outVal = nullptr)
        {
            if (outVal) *outVal = 0xFF;
            if (!oNtQueryInfoThread) return 0;
            uint8_t tbi[48] = {};
            if (oNtQueryInfoThread(GetCurrentThread(), 0, tbi, sizeof(tbi), nullptr) < 0) return 0;
            uintptr_t teb = 0, tlsArray = 0, tls = 0;
            memcpy(&teb, tbi + 8, sizeof(teb));
            if (!teb || !RawReadPtr(teb + kOff_Teb_TlsPointer, &tlsArray) || !tlsArray ||
                !RawReadPtr(tlsArray, &tls) || !tls) return 0;

            const uint16_t revision = core::GetGameVersion().revision;
            if (revision >= 3400)
            {
                const uintptr_t offset = revision >= 4014 ? kTls_RealmHeap_TU207 : kTls_RealmHeap_TU204;
                const uintptr_t address = tls + offset;
                uint8_t value = 0;
                if (!RawRead8(address, &value) || value > 1) return 0;
                if (outVal) *outVal = value;
                return address;
            }

            constexpr uintptr_t offsets[] = { kTls_RealmFlag_TU201, kTls_RealmFlag };
            for (uintptr_t offset : offsets)
            {
                const uintptr_t address = tls + offset;
                uint8_t value = 0;
                if (RawRead8(address, &value) && value <= 1)
                {
                    if (outVal) *outVal = value;
                    return address;
                }
            }
            return 0;
        }


        // Is this container a LIVE player character - i.e. the real store, and
        // not a copy of it?
        //
        // This test is load-bearing, and a bucket-count match is NOT enough.
        // Live evidence (2026-07-15): the commit hook does not only see other
        // ENTITIES' inventories - it also sees the insert planner's short-lived
        // DEEP COPIES of the player's own bucket array. Those copies mirror the
        // player ~99%, carry the same type tag, and match on bucket count, so
        // every content-based test waves them through; they are then freed, and
        // reading one later faults (that is exactly what took the in-game editor
        // down - a guarded read of a dead holder+0x18).
        //
        // The engine's own local-player test settles it. Every copy shares the
        // ORIGINAL's possessor pointer, and a possessor can only point back at
        // one character, so only the live one satisfies:
        //     *(*(c + 0xA0) + 0xD0) == c
        // Copies fail it, churned-away characters fail it (the client character
        // reallocates every few seconds - the same SelfPlayer churn god-mode
        // hit), and other entities fail it. It is self-validating: a wrong
        // offset resolves to nothing rather than to a plausible wrong object.
        bool IsLiveCharacter(uintptr_t c)
        {
            if (c < kMinPointer) return false;
            uintptr_t possessor = 0;
            if (!ReadPtr(c + kOff_Owner_Possessor, &possessor) || possessor < kMinPointer) return false;
            uintptr_t pawn = 0;
            if (!ReadPtr(possessor + kOff_Possessor_Pawn, &pawn)) return false;
            return pawn == c;
        }

        struct NativeInventoryOwner
        {
            uintptr_t owner = 0, sub = 0, comp = 0, holder = 0;
            int identity = -1;
        };

        bool ReadNativeInventoryOwner(uintptr_t owner, NativeEquipKind realm, NativeInventoryOwner& out)
        {
            NativeInventoryOwner value{};
            uintptr_t back = 0;
            if (!IsLiveCharacter(owner) || !ReadPtr(owner + kOff_Container_Sub, &value.sub) ||
                !ReadPtr(value.sub + 0x38, &value.comp) || GetNativeEquipKind(value.comp) != realm ||
                !ReadPtr(value.comp + 8, &back) || back != owner ||
                !ReadPtr(value.sub + kOff_Sub_Holder, &value.holder) || !HolderLooksValid(value.holder) ||
                !ReadPtr(value.holder + kOff_InvHolder_Container, &back) || back != owner) return false;
            value.owner = owner;
            value.identity = ReadNativeCharacterIdentity(owner, g_characterTableGlobal, 0, true);
            if (value.identity < 0) return false;
            out = value;
            return true;
        }

        struct NativeAddPair
        {
            NativeInventoryOwner server{}, client{};
            ActorRegistryView registry{};
            RegistryActor binding{};
            uintptr_t root = 0, manager = 0, data = 0;
            uint32_t count = 0, index = 0;
        };

        bool NativeAddPairCurrent(const NativeAddPair& pair)
        {
            uintptr_t now = 0; uint32_t count = 0;
            if (Player::GetControlledOwner() != pair.server.owner ||
                !ReadPtr(Player::GetCharMgrGlobal(), &now) || now != pair.root ||
                !ReadPtr(pair.root, &now) || now != pair.manager ||
                !ReadPtr(pair.manager + kOff_CharMgr_ListData, &now) || now != pair.data ||
                !Read32(pair.manager + kOff_CharMgr_ListCount, &count) || count != pair.count || pair.index >= count ||
                !ReadPtr(pair.data + uintptr_t{pair.index} * 8, &now) || now != pair.server.owner ||
                !pair.registry.Same(ReadActorRegistry(Dye::ClientRegistryGlobal())) ||
                !RegistryActorCurrent(pair.registry, pair.binding)) return false;
            NativeInventoryOwner server{}, client{};
            return ReadNativeInventoryOwner(pair.server.owner, NativeEquipKind::Server, server) &&
                ReadNativeInventoryOwner(pair.client.owner, NativeEquipKind::Client, client) &&
                server.sub == pair.server.sub && server.comp == pair.server.comp && server.holder == pair.server.holder &&
                client.sub == pair.client.sub && client.comp == pair.client.comp && client.holder == pair.client.holder &&
                server.identity == pair.server.identity && client.identity == server.identity;
        }

        // The manager owns server bodies; the dye-ack registry owns client
        // bodies. D0/D8 are siblings inside a realm, never a realm bridge.
        bool ResolveNativeAddPair(NativeAddPair& out)
        {
            NativeAddPair pair{};
            if (!ReadNativeInventoryOwner(Player::GetControlledOwner(), NativeEquipKind::Server, pair.server) ||
                !ReadPtr(Player::GetCharMgrGlobal(), &pair.root) || !ReadPtr(pair.root, &pair.manager) ||
                !ReadPtr(pair.manager + kOff_CharMgr_ListData, &pair.data) ||
                !Read32(pair.manager + kOff_CharMgr_ListCount, &pair.count) || !pair.count || pair.count > kCharList_MaxCount)
                return false;
            for (; pair.index < pair.count; ++pair.index)
            {
                uintptr_t owner = 0;
                if (!ReadPtr(pair.data + uintptr_t{pair.index} * 8, &owner)) return false;
                if (owner == pair.server.owner) break;
            }
            if (pair.index == pair.count) return false;
            pair.registry = ReadActorRegistry(Dye::ClientRegistryGlobal());
            if (!pair.registry.bucketCount) return false;
            for (uint32_t bucket = 0; bucket < pair.registry.bucketCount; ++bucket)
            {
                uint32_t count = 0;
                if (!Read32(pair.registry.buckets + uintptr_t{bucket} * 0x100, &count) || count > 31) return false;
                for (uint32_t row = 0; row < count; ++row)
                {
                    const auto binding = ReadRegistryActor(pair.registry, bucket, row);
                    NativeInventoryOwner client{};
                    if (!ReadNativeInventoryOwner(binding.owner, NativeEquipKind::Client, client) ||
                        client.identity != pair.server.identity) continue;
                    if (pair.client.owner) return false; // ambiguous twins/clones fail closed
                    pair.client = client;
                    pair.binding = binding;
                }
            }
            if (!pair.client.owner || pair.client.holder == pair.server.holder || !NativeAddPairCurrent(pair)) return false;
            out = pair;
            return true;
        }

        // A coherent copy of the capture list. Taken under the lock so a reader
        // can never pair one candidate's container with another's holder while
        // the game thread compacts the array.
        int SnapshotCandidates(Candidate* out)
        {
            if (!g_candLockInit) return 0;
            EnterCriticalSection(&g_candLock);
            const int n = g_candCount.load(std::memory_order_relaxed);
            for (int i = 0; i < n; ++i) out[i] = g_cand[i];
            LeaveCriticalSection(&g_candLock);
            return n;
        }

        // The SERVER-authority holder, resolved from the blind capture list.
        // Deferred to read time on purpose: only now is the client container
        // resolvable, so only now can we say which candidate is NOT it.
        //
        // Live-proven shape (2026-07-15): load-time commit yields two server
        // containers (arena+0xF0200 and +0xF0500) that getHolder() to the SAME
        // holder, plus the client container. A candidate must be a LIVE player
        // character (see IsLiveCharacter) AND mirror the client's bucket count -
        // the first rejects the planner's copies and anything stale, the second
        // rejects a merchant's container passing through commit.
        //
        // Nothing here discards captures when the client container changes,
        // which is tempting and is a trap: loading a save commits the server
        // containers BEFORE the new client container exists, so "the client
        // changed, drop what we gathered against the old one" deletes the new
        // save's server capture moments after taking it - and no further commit
        // fires without a pickup/drop, so the editor stays locked for the rest
        // of the session. That was the reload bug. Staleness is handled by
        // judging each candidate on its own merits below instead: a churned-away
        // client, a freed container and a planner copy all fail IsLiveCharacter,
        // which is what the test is for.
        // The server-realm body hangs off the same possessor as the client
        // one: possessor+0xD8 -> server pawn -> sub+0xB8 -> server holder
        // (live-verified on 3462; see kOff_Possessor_ServerPawn). This is the
        // holder the reconcile actually writes, so resolving it here removes
        // the candidate-scan guesswork entirely.
        uintptr_t ServerPawnHolder()
        {
            const uintptr_t clientC = ResolveClientContainer();
            if (clientC < kMinPointer) return 0;
            const uintptr_t possessor = [&] {
                uintptr_t p = 0;
                return ReadPtr(clientC + kOff_Owner_Possessor, &p) ? p : 0;
            }();
            if (possessor < kMinPointer) return 0;
            uintptr_t serverPawn = 0;
            if (!ReadPtr(possessor + kOff_Possessor_ServerPawn, &serverPawn) ||
                serverPawn < kMinPointer || serverPawn == clientC)
                return 0;
            // Round-trip gate: the server pawn's possessor must hand it back.
            uintptr_t back = 0;
            if (!ReadPtr(serverPawn + kOff_Owner_Possessor, &back) || back < kMinPointer)
                return 0;
            uintptr_t pawn2 = 0;
            if (!ReadPtr(back + kOff_Possessor_ServerPawn, &pawn2) || pawn2 != serverPawn)
                return 0;
            uintptr_t sub = 0;
            if (!ReadPtr(serverPawn + kOff_Container_Sub, &sub) || sub < kMinPointer)
                return 0;
            uintptr_t holder = 0;
            if (!ReadPtr(sub + kOff_Sub_Holder, &holder) || !HolderLooksValid(holder))
                return 0;
            return holder;
        }

        // --- The SAVE copy of the inventory (live-verified 3462) -------------
        // The game keeps TWO independent inventories. What we used to call the
        // "server holder" (possessor+0xD8 -> pawn -> sub+0xB8) turned out to be
        // a THIRD, near-empty holder (count=100, used=1, max=50) that the live
        // systems never read - which is exactly why an added item only appeared
        // after a save+load.
        //
        // The real second copy is a parallel bucket array carrying the SAME
        // instance ids at the same indices (proven by a memory-wide scan: one
        // mirror across 3.3 GB, its own holder, its own container).
        //
        // Resolving it needs NO scan: the commit hook already captures every
        // holder during a save load, so the copy is sitting in g_cand. The old
        // filter rejected it because it demanded IsLiveCharacter(container) -
        // the save copy's container is not a possessed pawn. The discriminator
        // that actually works is the slot signature: the twin's pack bucket has
        // the same COUNT and the same instance id in slot 0 as the client's.
        // Compare the first few rows of two slot arrays. Both -1 rows count
        // as equal (dropped rows). Used to validate a mirror candidate.
        bool LooksLikeSaveCopyRange(uintptr_t candSlots, uintptr_t clientSlots, uint16_t count)
        {
            if (candSlots < kMinPointer || clientSlots < kMinPointer || !count) return false;
            const uintptr_t stride = SlotStride();
            const int probes = count < 8 ? count : 8;
            int eq = 0;
            for (int i = 0; i < probes; ++i)
            {
                uint64_t a = 0, b = 0;
                if (!Read64(candSlots + static_cast<uintptr_t>(i) * stride, &a) ||
                    !Read64(clientSlots + static_cast<uintptr_t>(i) * stride, &b)) return false;
                if (a == b) ++eq;
                else if (a == 0xFFFFFFFFFFFFFFFF && b == 0xFFFFFFFFFFFFFFFF) ++eq;
            }
            return eq >= (probes + 1) / 2; // majority equal
        }

        bool LooksLikeSaveCopy(uintptr_t holder, uintptr_t clientPackSlot0, uint16_t wantCount)
        {
            if (holder < kMinPointer || !clientPackSlot0) return false;
            uintptr_t buckets = 0; uint32_t n = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return false;
            if (!Read32(holder + kOff_InvHolder_Count, &n) || !n || n > 4096) return false;
            for (uint32_t i = 0; i < n; ++i)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
                uint16_t cnt = 0;
                if (!Read16(b + kOff_InvBucket_Count, &cnt) || cnt != wantCount) return false;
                uintptr_t slots = 0;
                if (!ReadPtr(b + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) return false;
                if (slots == clientPackSlot0) return false; // that IS the client array
                uint64_t a = 0, bb = 0;
                if (!Read64(slots, &a) || !Read64(clientPackSlot0, &bb) || a != bb || !a) return false;
                // second slot must line up as well - kills coincidental matches
                uint64_t a2 = 0, b2 = 0;
                if (wantCount > 1 && (!Read64(slots + SlotStride(), &a2) ||
                                      !Read64(clientPackSlot0 + SlotStride(), &b2) || a2 != b2))
                    return false;
                return true;
            }
            return false;
        }

        // --- Background mirror scan (offset-free) ----------------------------
        // The save copy cannot be found from any hardcoded offset: it is a
        // parallel allocation carrying the SAME instance ids at the same slot
        // indices. A memory-wide scan finds exactly one such array (proven at
        // 3462, one mirror in 3.3 GB). Doing that on the game thread would
        // stall for seconds, so it runs on a worker and only publishes.
        constexpr int kMaxPackCopies = 8;
        int ResolveAllPackCopies(uintptr_t clientPackSlots, uint16_t clientCount,
                                 uintptr_t* outSlots);

        std::atomic<uintptr_t> g_mirrorHolder{ 0 };
        std::atomic<uintptr_t> g_mirrorScanGeneration{ 0 };
        std::atomic<bool>      g_mirrorScanBusy{ false };
        // Copy cache: the multi-copy scan takes seconds and MUST NOT run on
        // the game thread (frame drop on every add). Resolved once in the
        // background, reused until invalidated (save load, holder change).
        static std::atomic<uintptr_t> g_packCopies[kMaxPackCopies] = {};
        static std::atomic<int>       g_packCopyCount{ 0 };
        static std::atomic<uint64_t>  g_packCopiesGen{ 0 };   // bump = re-scan wanted
        static std::atomic<bool>      g_packCopiesBusy{ false };

        void InvalidatePackCopies()
        {
            g_packCopiesGen.fetch_add(1, std::memory_order_release);
            g_packCopyCount.store(0, std::memory_order_release);
        }

        // Worker: re-resolve all copies into the cache (background thread).
        void ResolvePackCopiesWorker(uintptr_t clientPackSlots, uint16_t clientCount, uint64_t gen)
        {
            if (g_packCopiesBusy.exchange(true, std::memory_order_acq_rel)) return;
            uintptr_t found[kMaxPackCopies] = {};
            const int n = ResolveAllPackCopies(clientPackSlots, clientCount, found);
            if (n > 0 && g_packCopiesGen.load(std::memory_order_acquire) == gen)
            {
                for (int i = 0; i < n; ++i)
                    g_packCopies[i].store(found[i], std::memory_order_release);
                g_packCopyCount.store(n, std::memory_order_release);
            }
            g_packCopiesBusy.store(false, std::memory_order_release);
        }

        // Fast path: cached copies that still validate (2 reads each).
        // If the cache is empty/stale, kick a background re-scan and return
        // just the client (caller still writes the client row synchronously).


        void ScanForMirror(uintptr_t clientSlots, uint16_t wantCount)
        {
            if (!clientSlots || wantCount < 2) return;
            if (g_mirrorScanBusy.exchange(true, std::memory_order_acq_rel)) return;
            g_mirrorScanBusy.store(false, std::memory_order_release); // release immediately:
            // ScanForMirror runs on its own detached worker and never re-enters,
            // so the flag only guards against a double spawn.

            const uintptr_t stride = SlotStride();
            // Five anchors spread across the pack: one match can be a
            // coincidence, five at the same 0xC8 pitch cannot.
            struct Anchor { uint16_t idx; uint64_t id; };
            Anchor anchors[5]{};
            int nAnchors = 0;
            for (uint16_t i = 0; i < wantCount && nAnchors < 5; i += 10)
            {
                uint64_t v = 0;
                if (!Read64(clientSlots + static_cast<uintptr_t>(i) * stride, &v)) break;
                if (v > 0 && v < 0x1000000)
                {
                    anchors[nAnchors].idx = i;
                    anchors[nAnchors].id = v;
                    ++nAnchors;
                }
            }
            if (nAnchors < 2) return;
            const uint64_t id0 = anchors[0].id;
            const uint16_t idx0 = anchors[0].idx;

            // Bulk reads only: a per-qword guarded Read64 over gigabytes is
            // hundreds of millions of SEH frames and would take minutes.
            // No std::vector: __try cannot coexist with object unwinding in
            // this function. A raw block keeps SEH legal.
            static thread_local uint8_t* t_buf = nullptr;
            static thread_local size_t   t_cap = 0;

            uintptr_t foundArray = 0;
            MEMORY_BASIC_INFORMATION mbi{};
            uintptr_t a = 0x1000000000ULL;
            uint64_t scanned = 0;
            const uint64_t budget = 0xC00000000ULL; // 48 GB cap - heap lives at ~4.7 TB (live-proven 2026-11-12; the old [1 TB,+6 GB] window never reached the mirror)
            while (a < 0x7FF000000000ULL && scanned < budget && !foundArray)
            {
                if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)))
                {
                    a += 0x1000000ULL;
                    continue;
                }
                const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                const size_t size = mbi.RegionSize;
                const bool containsClient =
                    clientSlots >= base && clientSlots < base + size;
                if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                    mbi.Protect == PAGE_READWRITE && size >= stride * 2 &&
                    size <= 0x10000000 && !containsClient)
                {
                    if (size > t_cap) { free(t_buf); t_buf = static_cast<uint8_t*>(malloc(size)); t_cap = t_buf ? size : 0; }
                    if (!t_buf) return;
                    if (!mem::ReadBytes(base, t_buf, size)) { a = base + size; continue; }
                    const uint8_t* p = t_buf;
                    const size_t n = size;
                    for (size_t off = 0; off + stride + 8 <= n; off += 8)
                    {
                        uint64_t v = 0;
                        memcpy(&v, p + off, 8);
                        if (v != id0) continue;
                        // all anchors must sit at the same 0xC8 pitch
                        bool all = true;
                        for (int k = 1; k < nAnchors; ++k)
                        {
                            const size_t o2 = off + static_cast<size_t>(anchors[k].idx - idx0) * stride;
                            uint64_t vk = 0;
                            if (o2 + 8 > n) { all = false; break; }
                            memcpy(&vk, p + o2, 8);
                            if (vk != anchors[k].id) { all = false; break; }
                        }
                        if (all) { foundArray = base + off; break; }
                    }
                    scanned += size;
                }
                a = base + size;
                if (!size) a += 0x1000000ULL;
            }
            if (!foundArray)
            {
                LOG_INFO("inventory: mirror scan done, no twin found (scanned %llu MB).",
                         static_cast<unsigned long long>(scanned / (1024ull * 1024ull)));
                return;
            }

            // The bucket that points at the mirror array, then the holder whose
            // bucket array contains that bucket.
            uintptr_t bucket = 0;
            {
                uintptr_t a2 = 0x1000000000ULL; uint64_t s2 = 0;
                while (a2 < 0x7FF000000000ULL && s2 < budget && !bucket)
                {
                    if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a2), &mbi, sizeof(mbi)))
                    { a2 += 0x1000000ULL; continue; }
                    const uintptr_t b2 = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                    const size_t sz2 = mbi.RegionSize;
                    if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                        mbi.Protect == PAGE_READWRITE && sz2 >= 0x1000 && sz2 <= 0x10000000)
                    {
                        if (sz2 > t_cap) { free(t_buf); t_buf = static_cast<uint8_t*>(malloc(sz2)); t_cap = t_buf ? sz2 : 0; }
                        if (!t_buf) return;
                        if (!mem::ReadBytes(b2, t_buf, sz2)) { a2 = b2 + sz2; continue; }
                        const uint8_t* p = t_buf;
                        for (size_t off = 0; off + 8 <= sz2; off += 8)
                        {
                            uint64_t v = 0;
                            memcpy(&v, p + off, 8);
                            if (v != foundArray) continue;
                            const uintptr_t cand = b2 + off; // bucket+0x00
                            uint16_t bt = 0;
                            if (!Read16(cand + kOff_InvBucket_Type, &bt)) continue;
                            if (bt == 1) { bucket = cand; break; }
                        }
                        s2 += sz2;
                    }
                    a2 = b2 + sz2;
                    if (!sz2) a2 += 0x1000000ULL;
                }
            }

            uintptr_t holder = 0;
            if (bucket)
            {
                uintptr_t a3 = 0x1000000000ULL; uint64_t s3 = 0;
                while (a3 < 0x7FF000000000ULL && s3 < budget && !holder)
                {
                    if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a3), &mbi, sizeof(mbi)))
                    { a3 += 0x1000000ULL; continue; }
                    const uintptr_t b3 = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                    const size_t sz3 = mbi.RegionSize;
                    if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                        mbi.Protect == PAGE_READWRITE && sz3 >= 0x1000 && sz3 <= 0x10000000)
                    {
                        if (sz3 > t_cap) { free(t_buf); t_buf = static_cast<uint8_t*>(malloc(sz3)); t_cap = t_buf ? sz3 : 0; }
                        if (!t_buf) return;
                        if (!mem::ReadBytes(b3, t_buf, sz3)) { a3 = b3 + sz3; continue; }
                        const uint8_t* p = t_buf;
                        for (size_t off = 0; off + 8 <= sz3; off += 8)
                        {
                            uint64_t v = 0;
                            memcpy(&v, p + off, 8);
                            if (v != bucket) continue;
                            const uintptr_t cand = (b3 + off) - kOff_InvHolder_Buckets;
                            if (cand < 0x1000000000ULL) continue;
                            uint32_t bc = 0;
                            if (!Read32(cand + kOff_InvHolder_Count, &bc) || !bc || bc > 4096) continue;
                            holder = cand;
                            break;
                        }
                        s3 += sz3;
                    }
                    a3 = b3 + sz3;
                    if (!sz3) a3 += 0x1000000ULL;
                }
            }
            if (holder)
            {
                g_mirrorHolder.store(holder, std::memory_order_release);
                LOG_OK("inventory: SAVE copy resolved by memory scan @ 0x%p (array 0x%p) - "
                       "added items land where live play reads them.",
                       reinterpret_cast<void*>(holder), reinterpret_cast<void*>(foundArray));
            }
            else
                LOG_INFO("inventory: mirror array found at 0x%p but no owning holder "
                         "(bucket=%p).", reinterpret_cast<void*>(foundArray),
                         reinterpret_cast<void*>(bucket));
        }

        uintptr_t ServerHolder()
        {
            // The REAL save copy wins over every heuristic: writes there are
            // what make an added item visible in live play, not just after a
            // load. It is found among the holders the commit hook captured
            // during the save load (no scan, no hook of our own).
            // The cache is pinned to ONE world load. After a reload the old
            // holder is freed and its pages get reused, so writing through it
            // faults inside the engine's own setter (live-caught: first load
            // fine, second load crashed). Every use re-validates against the
            // live client signature instead of trusting the pointer.
            static uintptr_t s_saveCopy = 0;
            static uintptr_t s_saveCopyContainer = 0;
            static uintptr_t s_saveCopyClientSlots = 0;
            uintptr_t clientContainerNow = ResolveClientContainer();
            if (s_saveCopy && (!HolderLooksValid(s_saveCopy) ||
                               s_saveCopyContainer != clientContainerNow))
            {
                s_saveCopy = 0;
                s_saveCopyContainer = 0;
                s_saveCopyClientSlots = 0;
            }
            if (!s_saveCopy && clientContainerNow)
            {
                const uintptr_t ch = CurrentHolder();
                uintptr_t clientBuckets = 0, pack = 0;
                uint32_t bn = 0;
                if (ch >= kMinPointer &&
                    ReadPtr(ch + kOff_InvHolder_Buckets, &clientBuckets) && clientBuckets >= kMinPointer &&
                    Read32(ch + kOff_InvHolder_Count, &bn) && bn && bn < 4096)
                {
                    for (uint32_t i = 0; i < bn; ++i)
                    {
                        uintptr_t b = 0; uint16_t t = 0;
                        if (!ReadPtr(clientBuckets + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                        if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) { pack = b; break; }
                    }
                }
                if (pack)
                {
                    uintptr_t clientSlots = 0; uint16_t wantCount = 0;
                    if (ReadPtr(pack + kOff_InvBucket_Slots, &clientSlots) && clientSlots >= kMinPointer &&
                        Read16(pack + kOff_InvBucket_Count, &wantCount) && wantCount)
                    {
                        Candidate snap[kMaxCandidates] = {};
                        const int n = SnapshotCandidates(snap);
                        for (int i = 0; i < n; ++i)
                        {
                            const uintptr_t h = snap[i].holder ? snap[i].holder
                                                               : HolderForContainer(snap[i].container);
                            if (!h || h == ch) continue;
                            if (LooksLikeSaveCopy(h, clientSlots, wantCount))
                            {
                                s_saveCopy = h;
                                s_saveCopyContainer = clientContainerNow;
                                s_saveCopyClientSlots = clientSlots;
                                LOG_OK("inventory: SAVE copy of the inventory found @ 0x%p - "
                                       "added items now land where live play reads them.",
                                       reinterpret_cast<void*>(h));
                                break;
                            }
                        }
                    }
                }
            }
            if (s_saveCopy && HolderLooksValid(s_saveCopy))
            {
                // Cheap liveness check: the mirrored slot array must still be
                // the one behind the current client pack, and its first id must
                // still match. A reload breaks both.
                uintptr_t stillPackSlots = 0; uint16_t stillCount = 0;
                const uintptr_t chNow = CurrentHolder();
                bool stillValid = false;
                if (chNow >= kMinPointer && s_saveCopyClientSlots)
                {
                    uintptr_t cb = 0; uint32_t cn = 0;
                    if (ReadPtr(chNow + kOff_InvHolder_Buckets, &cb) && cb >= kMinPointer &&
                        Read32(chNow + kOff_InvHolder_Count, &cn) && cn && cn < 4096)
                    {
                        for (uint32_t i = 0; i < cn; ++i)
                        {
                            uintptr_t b = 0; uint16_t t = 0;
                            if (!ReadPtr(cb + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                            if (Read16(b + kOff_InvBucket_Type, &t) && t == 1)
                            {
                                uintptr_t sl = 0;
                                if (ReadPtr(b + kOff_InvBucket_Slots, &sl) && sl == s_saveCopyClientSlots &&
                                    Read16(b + kOff_InvBucket_Count, &stillCount))
                                    stillValid = true;
                                break;
                            }
                        }
                    }
                }
                if (stillValid)
                {
                    g_serverHolder.store(s_saveCopy, std::memory_order_release);
                    return s_saveCopy;
                }
                LOG_INFO("inventory: SAVE copy cache dropped (world reloaded) - will re-resolve.");
                s_saveCopy = 0;
                s_saveCopyContainer = 0;
                s_saveCopyClientSlots = 0;
            }
            // The scan result, once a worker has it.
            if (const uintptr_t scannedHolder = g_mirrorHolder.load(std::memory_order_acquire))
            {
                if (HolderLooksValid(scannedHolder))
                {
                    g_serverHolder.store(scannedHolder, std::memory_order_release);
                    return scannedHolder;
                }
                g_mirrorHolder.store(0, std::memory_order_release);
            }
            // Kick one background scan per world load when the cheap paths miss.
            {
                static uintptr_t s_scanForSlots = 0;
                const uintptr_t ch2 = CurrentHolder();
                uintptr_t cb2 = 0, pk2 = 0, slots2 = 0;
                uint32_t bn2 = 0; uint16_t cnt2 = 0;
                if (ch2 >= kMinPointer && ReadPtr(ch2 + kOff_InvHolder_Buckets, &cb2) && cb2 >= kMinPointer &&
                    Read32(ch2 + kOff_InvHolder_Count, &bn2) && bn2 && bn2 < 4096)
                {
                    for (uint32_t i = 0; i < bn2; ++i)
                    {
                        uintptr_t b = 0; uint16_t t = 0;
                        if (!ReadPtr(cb2 + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                        if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) { pk2 = b; break; }
                    }
                }
                if (pk2 && ReadPtr(pk2 + kOff_InvBucket_Slots, &slots2) && slots2 >= kMinPointer &&
                    Read16(pk2 + kOff_InvBucket_Count, &cnt2) && slots2 != s_scanForSlots)
                {
                    s_scanForSlots = slots2;

                    try { std::thread([slots2, cnt2] { ScanForMirror(slots2, cnt2); }).detach(); }
                    catch (...) {}
                }
            }
            // Realm-pawn path next: exact, self-validating, realm-independent.
            if (const uintptr_t direct = ServerPawnHolder();
                direct && direct != CurrentHolder() && HolderLooksValid(direct))
            {
                const uintptr_t cc = ResolveClientContainer();
                g_serverHolder.store(direct, std::memory_order_release);
                if (cc >= kMinPointer)
                {
                    uintptr_t possessor = 0;
                    if (ReadPtr(cc + kOff_Owner_Possessor, &possessor) && possessor >= kMinPointer)
                    {
                        uintptr_t sp = 0;
                        if (ReadPtr(possessor + kOff_Possessor_ServerPawn, &sp) && sp >= kMinPointer)
                            g_serverContainer.store(sp, std::memory_order_release);
                    }
                }
                return direct;
            }
            const uintptr_t clientC = ResolveClientContainer();
            const uintptr_t clientH = CurrentHolder();
            if (!clientC || !clientH) return 0;
            const uint32_t want = HolderBucketCount(clientH);
            if (!want) return 0;

            const ULONGLONG now     = GetTickCount64();
            const uintptr_t cached  = g_serverHolder.load(std::memory_order_acquire);
            const uintptr_t cachedC = g_serverContainer.load(std::memory_order_acquire);
            // 1. Fast path: if cached holder is valid and mirrors client buckets
            if (cached && cached != clientH && cachedC != clientC && IsLiveCharacter(cachedC) &&
                HolderForContainer(cachedC) == cached && HolderBucketCount(cached) == want)
            {
                g_serverTick.store(now, std::memory_order_relaxed);
                return cached;
            }

            // 2. Scan candidate list captured from engine commits
            static SRWLOCK scanLock = SRWLOCK_INIT;
            if (!TryAcquireSRWLockExclusive(&scanLock)) return 0;
            struct UnlockScan { SRWLOCK* lock; ~UnlockScan() { ReleaseSRWLockExclusive(lock); } } unlock{&scanLock};
            static ULONGLONG nextScan = 0;
            static uintptr_t scanClient = 0, scanData = 0;
            static uint32_t scanIndex = 0;
            if (scanClient != clientC) { scanClient = clientC; scanData = 0; scanIndex = 0; }
            if (now < nextScan) return 0;
            nextScan = now + 100;
            Candidate snap[kMaxCandidates] = {};
            const int n = SnapshotCandidates(snap);
            for (int i = 0; i < n; ++i)
            {
                const uintptr_t c = snap[i].container;
                if (!c || c == clientC || !IsLiveCharacter(c)) continue;

                uintptr_t h = HolderForContainer(c);
                if (!h || h == clientH) continue;
                if (!HolderLooksValid(h)) continue;
                if (HolderBucketCount(h) != want) continue;
                g_serverHolder.store(h, std::memory_order_release);
                g_serverContainer.store(c, std::memory_order_release);
                g_serverTick.store(now, std::memory_order_relaxed);
                return h;
            }

            // Proactive search uses the same liveness checks as captures.
            for (int p = 0; p < 3; ++p)
            {
                const uintptr_t own = Player::GetOwner(p);
                if (own && own != clientC && IsLiveCharacter(own))
                {
                    uintptr_t h = HolderForContainer(own);
                    if (h && h != clientH && HolderBucketCount(h) == want)
                    {
                        g_serverHolder.store(h, std::memory_order_release);
                        g_serverContainer.store(own, std::memory_order_release);
                        g_serverTick.store(now, std::memory_order_relaxed);
                        return h;
                    }
                }
                const uintptr_t act = Player::GetActor(p);
                if (act && act != clientC && IsLiveCharacter(act))
                {
                    uintptr_t h = HolderForContainer(act);
                    if (h && h != clientH && HolderBucketCount(h) == want)
                    {
                        g_serverHolder.store(h, std::memory_order_release);
                        g_serverContainer.store(act, std::memory_order_release);
                        g_serverTick.store(now, std::memory_order_relaxed);
                        return h;
                    }
                }
            }

            const uintptr_t charMgrGlobal = Player::GetCharMgrGlobal();
            if (charMgrGlobal >= kMinPointer)
            {
                uintptr_t ptrMgr = 0, mgr = 0, data = 0;
                if (ReadPtr(charMgrGlobal, &ptrMgr) && ptrMgr >= kMinPointer &&
                    ReadPtr(ptrMgr, &mgr) && mgr >= kMinPointer)
                {
                    uint32_t cCount = 0;
                    if (ReadPtr(mgr + kOff_CharMgr_ListData, &data) && data >= kMinPointer &&
                        Read32(mgr + kOff_CharMgr_ListCount, &cCount) && cCount > 0 && cCount <= kCharList_MaxCount)
                    {
                        if (scanData != data) { scanData = data; scanIndex = 0; }
                        for (uint32_t inspected = 0; inspected < cCount && inspected < 64; ++inspected)
                        {
                            if (scanIndex >= cCount) scanIndex = 0;
                            const uint32_t i = scanIndex++;
                            uintptr_t candOwner = 0;
                            if (ReadPtr(data + static_cast<uintptr_t>(i) * 8, &candOwner) &&
                                candOwner >= kMinPointer && candOwner != clientC && IsLiveCharacter(candOwner))
                            {
                                uint64_t td = 0;
                                uint8_t tag = 0;
                                if (Read64(candOwner + kOff_Owner_TypeDesc, &td) && td >= kMinPointer &&
                                    Read8(static_cast<uintptr_t>(td) + 1, &tag))
                                {
                                    if (((tag - 1) & 0xF7) == 0 || tag == 4 || tag == 59 || tag == 0x3B)
                                    {
                                        uintptr_t h = HolderForContainer(candOwner);
                                        if (h && h != clientH && HolderBucketCount(h) == want)
                                        {
                                            g_serverHolder.store(h, std::memory_order_release);
                                            g_serverContainer.store(candOwner, std::memory_order_release);
                                            g_serverTick.store(now, std::memory_order_relaxed);
                                            return h;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // Nothing usable yet
            g_serverHolder.store(0, std::memory_order_release);
            g_serverContainer.store(0, std::memory_order_release);
            return 0;
        }

        // The one place holder state is read: the durable walk is the source of
        // truth, and the hook-published holder is only a fallback for when the
        // core global could not be resolved at Install.
        //
        // The walk leads, rather than the cached hook value, because the cache
        // cannot be checked for staleness: loading a save frees the old holder,
        // and freed memory goes on reading back as a structurally sane bucket
        // array, so HolderLooksValid waves the corpse through and the editor
        // spends the session pointed at the previous save's inventory. The walk
        // starts from a global the engine itself repoints on load, so it cannot
        // be stale. It is five guarded reads - cheaper than the mistake.
        uintptr_t CurrentHolder()
        {
            const uintptr_t walked = ResolveHolderByWalk();
            if (walked)
            {
                g_holder.store(walked, std::memory_order_release);
                return walked;
            }
            // Readability is not current-world provenance after a reload.
            // A missing native chain must not revive the old captured holder.
            return 0;
        }

        // TU 2.00 diagnostics: dump the live holder's bucket table (count, each
        static void LogHolderBuckets(uintptr_t holder)
        {
            // Silenced to prevent periodic bucket dump log spam
            (void)holder;
        }

        // --- The hook: capture container + holder on the game thread --------
        int64_t __fastcall hkGetItemQty(void* container, uint16_t typeId, void* keyPtr)
        {
            if (!oGetItemQty) return 0;
            if (container && oGetHolder)
            {
                const ULONGLONG now = GetTickCount64();
                if (g_holder.load(std::memory_order_relaxed) < kMinPointer ||
                    now - g_holderTick.load(std::memory_order_relaxed) > 1000)
                {
                    g_holderTick.store(now, std::memory_order_relaxed);
                    void* h = nullptr;
                    __try { h = oGetHolder(container); }
                    __except (EXCEPTION_EXECUTE_HANDLER) { h = nullptr; }
                    if (reinterpret_cast<uintptr_t>(h) >= kMinPointer)
                    {
                        g_holder.store(reinterpret_cast<uintptr_t>(h), std::memory_order_release);
                    }
                }
            }

            int64_t realQty = 0;
            __try
            {
                realQty = oGetItemQty(container, typeId, keyPtr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                realQty = 0;
            }

            // NPC Gift requirement check (TU 2.01 IDB sub_14213C290 caller @ 0x14213C4A0, RVA 0x213C4A0):
            // Divides returned quantity by required recipe cost via `idiv [r14]`.
            // If the player owns at least 1 of the item, guarantee idiv >= 1 by returning >= 999.
            const void* retAddr = _ReturnAddress();
            static const uintptr_t s_moduleBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
            const uintptr_t rva = reinterpret_cast<uintptr_t>(retAddr) - s_moduleBase;
            if (rva >= 0x213C490 && rva <= 0x213C4D0)
            {
                if (realQty > 0)
                {
                    return (realQty > 999) ? realQty : 999;
                }

                // If container passed was server-holder or unindexed, check client bag directly
                const uintptr_t clientH = g_holder.load(std::memory_order_relaxed);
                if (clientH >= kMinPointer)
                {
                    uintptr_t buckets = 0;
                    uint32_t bcount = 0;
                    if (ReadPtr(clientH + kOff_InvHolder_Buckets, &buckets) && Read32(clientH + kOff_InvHolder_Count, &bcount) && buckets >= kMinPointer)
                    {
                        for (uint32_t b = 0; b < bcount && b < 16; ++b)
                        {
                            uintptr_t bucket = 0;
                            if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket) || bucket < kMinPointer) continue;
                            uintptr_t slots = 0;
                            uint16_t scount = 0;
                            if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || !Read16(bucket + kOff_InvBucket_Count, &scount) || slots < kMinPointer) continue;
                            for (uint16_t s = 0; s < scount && s < 1024; ++s)
                            {
                                const uintptr_t slotAddr = slots + static_cast<uintptr_t>(s) * core::GetSlotStride();
                                uint16_t tid = 0;
                                int64_t qty = 0;
                                if (Read16(slotAddr + kOff_InvSlot_TypeId, &tid) && tid == typeId)
                                {
                                    if (Read64(slotAddr + kOff_InvSlot_Quantity, &qty) && qty > 0)
                                        return (qty > 999) ? qty : 999;
                                }
                            }
                        }
                    }
                }
            }

            static uint16_t s_moneyTid = 0;
            if (!s_moneyTid)
            {
                s_moneyTid = Inventory::FindTypeIdByKey("Money_Copper");
            }
            if (s_moneyTid && typeId == s_moneyTid && g_walletSpoofValue != -1)
            {
                if (g_walletSpoofValue > realQty)
                    return g_walletSpoofValue;
            }

            if (g_campSpoofAddedValue > 0)
            {
                static uint16_t s_tCampMoney = 0, s_tCampFood = 0, s_tCampWeapon = 0, s_tCampTimber = 0, s_tCampStone = 0;
                static bool s_campInit = false;
                if (!s_campInit)
                {
                    s_tCampMoney = Inventory::FindTypeIdByKey("Money_Camp_Money");
                    s_tCampFood = Inventory::FindTypeIdByKey("Money_Camp_Food");
                    s_tCampWeapon = Inventory::FindTypeIdByKey("Money_Camp_Weapon");
                    s_tCampTimber = Inventory::FindTypeIdByKey("Money_Camp_Timber");
                    s_tCampStone = Inventory::FindTypeIdByKey("Money_Camp_Stone");
                    s_campInit = true;
                }

                if ((s_tCampMoney && typeId == s_tCampMoney) ||
                    (s_tCampFood && typeId == s_tCampFood) ||
                    (s_tCampWeapon && typeId == s_tCampWeapon) ||
                    (s_tCampTimber && typeId == s_tCampTimber) ||
                    (s_tCampStone && typeId == s_tCampStone))
                {
                    return realQty + g_campSpoofAddedValue;
                }
            }

            return realQty;
        }

        // --- Blind container capture (game thread) --------------------------

        // Drop candidates whose container is provably dead, compacting what is
        // left. Every load frees the containers of the one before it, so without
        // this the list fills with corpses after a few reloads and the capture
        // that would have unlocked the editor has nowhere to go. Call with
        // g_candLock held; touches nothing but guarded reads.
        void PruneDeadCandidates()
        {
            const ULONGLONG now = GetTickCount64();
            const int cnt = g_candCount.load(std::memory_order_relaxed);
            int keep = 0;
            for (int i = 0; i < cnt; ++i)
            {
                if (now - g_cand[i].tick > kCandGraceMs &&
                    (!HolderLooksValid(g_cand[i].holder) ||
                     HolderForContainer(g_cand[i].container) != g_cand[i].holder))
                    continue;
                g_cand[keep++] = g_cand[i];
            }
            for (int i = keep; i < cnt; ++i) g_cand[i] = Candidate{};
            g_candCount.store(keep, std::memory_order_release);
        }

        void NoteContainer(void* container)
        {
            const uintptr_t c = reinterpret_cast<uintptr_t>(container);
            if (c < kMinPointer || !oGetHolder || !g_candLockInit) return;

            // Resolving a container mid-construction can fault - never let that
            // take the process down (this runs during load, by definition).
            void* h = nullptr;
            __try { h = oGetHolder(container); }
            __except (EXCEPTION_EXECUTE_HANDLER) { h = nullptr; }
            if (reinterpret_cast<uintptr_t>(h) < kMinPointer) return;

            const ULONGLONG now = GetTickCount64();
            EnterCriticalSection(&g_candLock);
            int cnt = g_candCount.load(std::memory_order_relaxed);
            int at  = -1;
            for (int i = 0; i < cnt; ++i)
                if (g_cand[i].container == c) { at = i; break; }
            if (at < 0 && cnt >= kMaxCandidates)
            {
                PruneDeadCandidates(); // corpses from earlier loads; indices shift
                cnt = g_candCount.load(std::memory_order_relaxed);
            }
            if (at < 0 && cnt < kMaxCandidates) at = cnt;
            if (at < 0 && cnt == kMaxCandidates)
            {
                // Readable old heap objects must not block captures from a new load.
                at = 0;
                for (int i = 1; i < cnt; ++i)
                    if (g_cand[i].tick < g_cand[at].tick) at = i;
            }
            if (at >= 0)
            {
                g_cand[at].container = c;
                g_cand[at].holder    = reinterpret_cast<uintptr_t>(h);
                g_cand[at].tick      = now;
                if (at >= cnt) g_candCount.store(at + 1, std::memory_order_release); // publish last
            }
            LeaveCriticalSection(&g_candLock);
        }

        void NoteHolder(void* holder)
        {
            const uintptr_t h = reinterpret_cast<uintptr_t>(holder);
            if (h < kMinPointer || !g_candLockInit) return;
            if (!HolderLooksValid(h)) return;

            uintptr_t c = 0;
            ReadPtr(h + kOff_InvHolder_Container, &c);

            const ULONGLONG now = GetTickCount64();
            EnterCriticalSection(&g_candLock);
            int cnt = g_candCount.load(std::memory_order_relaxed);
            int at  = -1;
            for (int i = 0; i < cnt; ++i)
            {
                if (g_cand[i].holder == h || (c >= kMinPointer && g_cand[i].container == c))
                {
                    at = i;
                    break;
                }
            }
            if (at < 0 && cnt >= kMaxCandidates)
            {
                PruneDeadCandidates(); // corpses from earlier loads; indices shift
                cnt = g_candCount.load(std::memory_order_relaxed);
            }
            if (at < 0 && cnt < kMaxCandidates) at = cnt;
            if (at < 0 && cnt == kMaxCandidates)
            {
                at = 0;
                for (int i = 1; i < cnt; ++i)
                    if (g_cand[i].tick < g_cand[at].tick) at = i;
            }
            if (at >= 0)
            {
                g_cand[at].container = c;
                g_cand[at].holder    = h;
                g_cand[at].tick      = now;
                if (at >= cnt) g_candCount.store(at + 1, std::memory_order_release); // publish last
            }
            LeaveCriticalSection(&g_candLock);
        }

        // --- The commit hook: where the server container shows up at load ---
        void* __fastcall hkCommit(void* holder, void* err, void* a3, void* items,
                                  void* out, void* a6, void* a7, void* a8, void* a9,
                                  void* a10, void* a11, void* a12)
        {
            if (!oCommit) return nullptr;
            g_commitActive.fetch_add(1, std::memory_order_acq_rel);
            __try
            {
                __try { NoteHolder(holder); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                void* ret = oCommit(holder, err, a3, items, out, a6, a7, a8, a9, a10, a11, a12);
                __try { NoteHolder(holder); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                return ret;
            }
            __finally { g_inventoryMutation.fetch_add(1, std::memory_order_release); g_commitActive.fetch_sub(1, std::memory_order_release); }
        }

        // TU 2.04 capture path: the per-placement commit also receives the holder, in
        // both realms. The old transaction commit no longer carries a container.
        void* g_commitPlacementTarget = nullptr;
        static std::atomic<int> g_dispatchDumps{ 0 };
        static std::atomic<int> g_placementDumps{ 0 };

        void* __fastcall hkCommitPlacement4(void* holder, int* err, void* placement, uint16_t slotIdx)
        {
            g_commitActive.fetch_add(1, std::memory_order_acq_rel);
            __try
            {
                __try { NoteHolder(holder); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                // Placement capture: the dispatcher's output for ONE call. On a
                // game-side add (buy/loot) this names the slot layout our add
                // must reproduce. Max 8 dumps.
                {
                    const int n = g_placementDumps.fetch_add(1, std::memory_order_relaxed);
                    if (n < 8 && placement)
                    {
                        uint8_t buf[0x20]{};
                        for (int i = 0; i < 0x20; ++i)
                            if (!Read8(reinterpret_cast<uintptr_t>(placement) + i, &buf[i])) break;
                        char hex[0x20 * 3 + 1]{};
                        for (int i = 0; i < 0x20; ++i)
                            snprintf(hex + i * 3, 4, "%02X ", buf[i]);
                        LOG("inventory: placement #%d holder=%p slot=%u: %s",
                            n, holder, static_cast<unsigned>(slotIdx), hex);
                    }
                }
                return oCommitPlacement4(holder, err, placement, slotIdx);
            }
            __finally
            {
                g_inventoryMutation.fetch_add(1, std::memory_order_release);
                g_commitActive.fetch_sub(1, std::memory_order_acq_rel);
            }
        }

        // --- The holder-insert hook: second capture path ---------------------
        void* __fastcall hkHolderInsert(void* bucket, void* err, void* container, void* itemArr,
                                        uint16_t a5, void* a6, uint8_t a7, uint8_t a8, uint8_t a9)
        {
            if (!oHolderInsert) return nullptr;
            g_commitActive.fetch_add(1, std::memory_order_acq_rel);
            __try
            {
                __try { NoteContainer(container); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                void* ret = oHolderInsert(bucket, err, container, itemArr, a5, a6, a7, a8, a9);
                __try { NoteContainer(container); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                return ret;
            }
            __finally { g_inventoryMutation.fetch_add(1, std::memory_order_release); g_commitActive.fetch_sub(1, std::memory_order_release); }
        }

        bool OverrideExpandForType(uint16_t type, int value, uint16_t* out,
                                   uint16_t* outDef = nullptr)
        {
            uint16_t defSlots = 0, maxSlots = 0;
            if (!StorageSlotsForType(type, &defSlots, &maxSlots)) return false;
            if (value < 1) value = 1;
            // PE 1.0.0.4090 engine global g_MaxInventorySlots (0x1470390A8) is
            // 0x5B4 = 1460 across 49 call sites (InsertPlanner, UI grid, loops).
            // SetAllTableMaxSlots keeps _maxSlotCount >= target while leaving
            // _defaultSlotCount untouched at vanilla so expand is exact.
            constexpr int kEngineMaxSlots = 1460;
            if (value > kEngineMaxSlots)
                value = kEngineMaxSlots;

            *out = (value > defSlots) ? static_cast<uint16_t>(value - defSlots) : 0;
            if (outDef) *outDef = defSlots;
            return true;
        }

        // The bucket this setter call will land on - resolved the same way
        // the setter itself does (bucket+0x10 == type), so the capture is
        // keyed by the exact bucket the write hits.
        uintptr_t BucketByType(uintptr_t holder, uint16_t type)
        {
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return 0;
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;
                uint16_t t = 0;
                if (Read16(bucket + kOff_InvBucket_Type, &t) && t == type) return bucket;
            }
            return 0;
        }

        // ---- Slot-array growth -------------------------------------------------
        // The storage's slot rows live in a vector INSIDE the bucket:
        //   bucket+0x00 data ptr, +0x08 size (u16 rows constructed),
        //   +0x0C capacity (u32). The insert planner's full-check is
        //     needed + used > min(cap, size)
        // so raising the cap alone leaves the EFFECTIVE limit at the array
        // size (live 2.04.08: cap=700, size=200, "inventory full" at 200).
        // The engine's own vector reallocator (kSig_InvSlotArrayRealloc)
        // is (vector*, newCapacity): allocates N * stride, move-constructs
        // every existing row into the new block, destroys the old ones,
        // then stores data ptr + capacity. It does NOT touch size. An
        // empty row is the engine's own pattern: typeId 0xFFFF, the rest
        // zero (verified live on rows 150/198/199). Growing therefore is:
        //   realloc(cap) -> stamp rows [size, cap) empty -> size = cap.
        //
        // GAME THREAD ONLY. The reallocator runs inside the game's allocator
        // with no lock of its own. A 2026-11-25 experiment invoked it from a
        // CreateRemoteThread stub while the game was mid-frame: the allocator
        // freed the old block under the render thread, process died with
        // C0000005 at +0x131F3D87 in a one-frame stack (thread 32684, not
        // the game thread 40464). Every caller below runs from Tick or a
        // hooked game call - never from a worker or an external thread.
        using SlotArrayRealloc_t = void*(__fastcall*)(void* vector, uint32_t newCapacity);
        SlotArrayRealloc_t oSlotArrayRealloc = nullptr;

        bool ResolveSlotArrayRealloc(bool modern)
        {
            if (oSlotArrayRealloc) return true;
            const char* sig = modern ? kSig_InvSlotArrayRealloc_TU207 : kSig_InvSlotArrayRealloc;
            const uintptr_t hit = mem::FindPattern(sig);
            if (!hit || mem::CountMatches(sig) != 1) return false;
            if (hit < kOff_InvSlotArrayRealloc_AnchorIn) return false;
            const uintptr_t fn = hit - kOff_InvSlotArrayRealloc_AnchorIn;
            uint8_t prologue[8] = {};
            if (!mem::ReadBytes(fn, prologue, sizeof(prologue)) ||
                prologue[0] != 0x48 || prologue[1] != 0x89 || prologue[2] != 0x5C ||
                prologue[3] != 0x24 || prologue[4] != 0x08 || prologue[5] != 0x48 ||
                prologue[6] != 0x89 || prologue[7] != 0x6C)
                return false;
            oSlotArrayRealloc = reinterpret_cast<SlotArrayRealloc_t>(fn);
            LOG_OK("inventory: slot-array realloc resolved @ 0x%p", reinterpret_cast<void*>(fn));
            return true;
        }

        // Grow one bucket's slot vector so size >= want. Returns true when the
        // array was grown (or already large enough). Never shrinks.
        bool GrowSlotArray(uintptr_t bucket, uint32_t want)
        {
            if (bucket < kMinPointer || want == 0 || want > 4096) return false;
            uintptr_t data = 0;
            uint16_t  size = 0;
            uint32_t  capacity = 0;
            if (!ReadPtr(bucket + kOff_InvBucket_Slots, &data) || data < kMinPointer) return false;
            if (!Read16(bucket + kOff_InvBucket_Count, &size)) return false;
            if (!Read32(bucket + kOff_InvBucket_Capacity, &capacity)) return false;
            if (size >= want) return true;

            const bool modern = core::GetGameVersion().revision >= 4014;
            if (!ResolveSlotArrayRealloc(modern))
            {
                static ULONGLONG s_lastReallocWarn = 0;
                const ULONGLONG now = GetTickCount64();
                if (now - s_lastReallocWarn > 30000)
                {
                    s_lastReallocWarn = now;
                    LOG_WARN("inventory: slot-array realloc not resolved - effective cap stays at the array size (%u).",
                             static_cast<unsigned>(size));
                }
                return false;
            }

            // The verified TrItemValue reallocator takes a requested capacity
            // and chooses max(requested, 2*oldCapacity+1), preserving size.
            if (capacity < want)
            {
                __try { oSlotArrayRealloc(reinterpret_cast<void*>(bucket), want); }
                __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
                if (!Read32(bucket + kOff_InvBucket_Capacity, &capacity) || capacity < want)
                    return false;
            }
            if (!ReadPtr(bucket + kOff_InvBucket_Slots, &data) || data < kMinPointer) return false;

            const uintptr_t stride = SlotStride();
            for (uint32_t i = size; i < want; ++i)
            {
                const uintptr_t row = data + static_cast<uintptr_t>(i) * stride;
                for (uintptr_t o = 0; o < stride; o += 8)
                {
                    const uint64_t v = (o == 0) ? 0xFFFFFFFFFFFFFFFFull
                                    : (o == 8) ? 0x000000000000FFFFull : 0ull;
                    if (!Write64(row + o, v)) return false;
                }
            }
            return Write16(bucket + kOff_InvBucket_Count, static_cast<uint16_t>(want));
        }

        // Shared post-call bookkeeping for both setter detours: after ANY
        // engine (re-)stamp of a bucket's expansion, re-apply the Slot Size
        // override for that type (or keep the fallback self-consistent when
        // there is no InventoryInfo row). SEH-guarded because it runs on the
        // game thread, possibly mid-transaction.
        void StampExpandOverride(void* holder, uint16_t type, uint16_t count)
        {
            __try
            {
                const State& st = State::Get();
                if (st.invSlotSize && Player::Ready() && !g_commitActive.load(std::memory_order_acquire))
                {
                    uint16_t expand = 0;
                    uint16_t defSlots = 0;
                    if (OverrideExpandForType(type, st.invSlotSizeVal, &expand, &defSlots))
                    {
                        const uintptr_t bucket = BucketByType(reinterpret_cast<uintptr_t>(holder), type);
                        if (bucket)
                        {
                            uint16_t used = 0;
                            if (Read16(bucket + kOff_InvBucket_UsedSlots, &used) && used <= 1460 &&
                                static_cast<uint32_t>(defSlots) + expand < used)
                                expand = (used > defSlots) ? static_cast<uint16_t>(used - defSlots) : 0;
                            const uint16_t finalCap = static_cast<uint16_t>(defSlots + expand);
                            UpsertOrigExpand(bucket, type, count);
                            Write16(bucket + kOff_InvBucket_ExpandSlots, expand);
                            Write16(bucket + kOff_InvBucket_DeltaRaw, expand);
                            Write16(bucket + kOff_InvBucket_DeltaClamped, expand);
                            Write16(bucket + kOff_InvBucket_MaxSlots, finalCap);
                            GrowSlotArray(bucket, finalCap);
                        }
                    }
                    else
                    {
                        const uintptr_t bucket = BucketByType(reinterpret_cast<uintptr_t>(holder), type);
                        if (bucket)
                        {
                            uint16_t curCap = 0, curExpand = 0;
                            if (Read16(bucket + kOff_InvBucket_MaxSlots, &curCap))
                            {
                                Read16(bucket + kOff_InvBucket_ExpandSlots, &curExpand);
                                defSlots = (curCap >= curExpand) ? static_cast<uint16_t>(curCap - curExpand) : 0;
                                uint16_t targetCap = static_cast<uint16_t>(st.invSlotSizeVal);
                                if (targetCap > 1460) targetCap = 1460;
                                uint16_t used = 0;
                                if (Read16(bucket + kOff_InvBucket_UsedSlots, &used) && used <= 1460 && targetCap < used)
                                    targetCap = used;
                                expand   = (static_cast<int>(targetCap) > defSlots)
                                           ? static_cast<uint16_t>(targetCap - defSlots) : 0;
                                const uint16_t finalCap = static_cast<uint16_t>(defSlots + expand);
                                UpsertOrigExpand(bucket, type, count);
                                Write16(bucket + kOff_InvBucket_ExpandSlots, expand);
                                Write16(bucket + kOff_InvBucket_DeltaRaw, expand);
                                Write16(bucket + kOff_InvBucket_DeltaClamped, expand);
                                Write16(bucket + kOff_InvBucket_MaxSlots, finalCap);
                                GrowSlotArray(bucket, finalCap);
                            }
                        }
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        // TU 2.02 detour: the setter is (holder, &err, bucketType r8w, count r9w)
        // - 4 args. The detour signature MUST match the target's convention or
        // MinHook's trampoline misroutes the registers.
        void* __fastcall hkSetExpandSlots20202(void* holder, int* outErr,
                                               uint16_t type, uint16_t count)
        {
            if (!oSetExpandSlots20202) return nullptr;
            void* ret = oSetExpandSlots20202(holder, outErr, type, count);
            StampExpandOverride(holder, type, count);
            return ret;
        }

        // TU <=2.01 detour: (holder, &err, unused, bucketType, count) - 5 args.
        void* __fastcall hkSetExpandSlots(void* holder, int* outErr, void* a3,
                                          uint16_t type, uint16_t count)
        {
            if (!oSetExpandSlots) return nullptr;
            void* ret = oSetExpandSlots(holder, outErr, a3, type, count);
            StampExpandOverride(holder, type, count);
            return ret;
        }

        // --- Used-count repair ------------------------------------------------
        // bucket+0x12 ("slots in use") is an INCREMENTAL accumulator the engine
        // maintains as ceil(quantity/stackMax) deltas inside its own add/remove
        // paths - and our quantity editor and Remove write around those paths
        // by design. A mega-stack quantity makes the discrepancy catastrophic
        // rather than cosmetic: loading a save rebuilds every bucket by pushing
        // each saved stack through that ceil math, so ONE edited stack of
        // 999999 against a vanilla stack max of 50 books 20000 "used" slots.
        // Live-caught 2026-07-15: storage 1 read used=27445 with cap=2000, at
        // which point the insert planner and the pickup free-space gate refuse
        // everything - "inventory full" beside a screen of empty slots, and
        // locked slots in the grouped UI, which derive from the same counter.
        //
        // The repair clamps used DOWN to the bucket's physical occupancy
        // (slots holding a real type with a positive quantity). In any state
        // the engine produced on its own the two are identical - the game
        // splits stacks at stackMax, so every occupied slot books exactly 1 -
        // which makes this a strict no-op on untouched inventories. Never
        // scales up: an undercount cannot refuse a pickup. The engine goes on
        // applying its own deltas on top of what we leave here, and any
        // re-drift (topping up a mega-stack still books a ceil-sized delta)
        // is re-clamped by the next pass.
        void RepairUsedSlots(uintptr_t holder)
        {
            if (!HolderLooksValid(holder)) return;
            // NEVER touch container metadata while a transaction is in flight.
            // Quest/trade/buy commits validate their own metadata checksums;
            // if we write used/cap mid-commit the validator sees a mismatch
            // and throws Error 298648703.
            if (g_commitActive.load(std::memory_order_acquire)) return;

            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return;

            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;
                uint16_t type = 0, used = 0;
                if (!Read16(bucket + kOff_InvBucket_Type, &type) || type == kInvSlot_EmptyType) continue;
                if (!Read16(bucket + kOff_InvBucket_UsedSlots, &used) || used == 0) continue;

                uintptr_t slots  = 0;
                uint16_t  scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount > 4096) continue;

                // Count only; item attributes must never be reinitialized here.
                uint16_t occ = 0;
                bool complete = true;
                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    int64_t  qty = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid)) { complete = false; break; }
                    if (tid == kInvSlot_EmptyType || tid == 0) continue;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &qty)) { complete = false; break; }
                    if (qty <= 0) continue;
                    ++occ;
                }

                if (complete && occ < used && !g_commitActive.load(std::memory_order_acquire))
                    Write16(bucket + kOff_InvBucket_UsedSlots, occ);
            }
        }

        // --- "*info" table resolvers (multi-anchor with semantic validation) -------
        // Validates candidate table singleton pointers in runtime memory:
        // checks non-zero row count, validity of defs array at +0x58 or +0x50.
        bool ValidateTableGlobal(uintptr_t tableGlobal, const char* expectedName = nullptr)
        {
            if (tableGlobal < kMinPointer) return false;
            uintptr_t table = 0;
            if (!ReadPtr(tableGlobal, &table) || table < kMinPointer) return false;
            InfoTableView view{};
            return ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014) && view.count > 0 && view.count <= 500000;
        }

        // The 16-bit-key table-resolver clone prologue (TU 1.10 - 1.15 legacy), ending at the
        // Universal Item Table Resolver Clone Prologue Matcher
        // Matches 1.14 (0x40 frame), 1.18 (0x50 frame) and TU 2.00 table resolver clone prologues
        uintptr_t FindItemPrologueAbove(uintptr_t match)
        {
            // TU 2.04 resolver: key arrives in edx (`mov edi,edx; mov rbx,cs:<table>`).
            // Checked first: the loader beside it opens with the old prologue.
            for (size_t back = 0x10; back <= 0x120; ++back)
            {
                __try
                {
                    const uint8_t* p = reinterpret_cast<const uint8_t*>(match - back);
                    if (p[0] == 0x8B && p[1] == 0xFA && p[2] == 0x48 && p[3] == 0x8B && p[4] == 0x1D)
                        return match - back + 2;
                }
                __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            // Anything else holding the table name is its loader, not the resolver.
            if (core::GetGameVersion().revision >= 3400) return 0;

            for (size_t back = 0x10; back <= 0x120; ++back)
            {
                const uintptr_t cand = match - back;
                __try
                {
                    const uint8_t* p = reinterpret_cast<const uint8_t*>(cand);
                    // 1. sub rsp, 50h / 40h (modern TU 2.00 fast table lookup)
                    if (p[0] == 0x48 && p[1] == 0x83 && p[2] == 0xEC && (p[3] == 0x50 || p[3] == 0x40))
                        return cand;
                    // 2. 48 89 5C 24 10 ...
                    if (p[0] == 0x48 && p[1] == 0x89 && p[2] == 0x5C && p[3] == 0x24 && p[4] == 0x10)
                        return cand;
                }
                __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            return 0;
        }

        struct TableHunt
        {
            const char* name;
            bool indirect;
            uintptr_t fn;
        };

        bool IsTableRef(uintptr_t match, void* ctx)
        {
            auto* h = static_cast<TableHunt*>(ctx);
            uintptr_t target = mem::ResolveRipAt(match, 7);
            if (h->indirect && (!ReadPtr(target, &target) || target < kMinPointer)) return false;
            char buf[64]{ 0 };
            if (!ReadCString(target, buf, sizeof(buf))) return false;
            if (_stricmp(buf, h->name) != 0) return false;

            const uintptr_t fn = FindItemPrologueAbove(match);
            if (fn)
            {
                h->fn = fn;
                return true;
            }
            return false;
        }

        uintptr_t FindTableGlobal(const char* name, bool indirect = false)
        {
            if (ModernInfo())
            {
                const char* pattern = nullptr;
                uintptr_t movOffset = 0;
                if (_stricmp(name, kStr_ItemInfoTable) == 0)
                { pattern = kSig_ItemInfoGlobal_TU207; movOffset = kOff_ItemInfoGlobal_TU207_RipIn; }
                else if (_stricmp(name, kStr_InventoryInfoTable) == 0) pattern = kSig_InventoryInfoGlobal_TU207;
                else if (_stricmp(name, kStr_ItemGroupInfoTable) == 0)
                { pattern = kSig_ItemGroupInfoGlobal_TU207; movOffset = kOff_ItemGroupInfoGlobal_TU207_RipIn; }
                else if (_stricmp(name, kStr_StringInfoTable) == 0)
                { pattern = kSig_StringInfoGlobal_TU207; movOffset = kOff_StringInfoGlobal_TU207_RipIn; }
                else if (_stricmp(name, "characterinfo") == 0)
                { pattern = kSig_InvGetHolder_TU207; movOffset = 0x0D; }
                if (pattern)
                {
                    if (mem::CountMatches(pattern, 2) != 1) return 0;
                    const uintptr_t site = mem::FindPattern(pattern);
                    if (!site) return 0;
                    const uintptr_t instruction = site + movOffset;
                    if (!info_keys_detail::ModuleAddress(instruction, 7)) return 0;
                    uint8_t opcode[3]{};
                    if (!mem::ReadBytes(instruction, opcode, sizeof(opcode)) ||
                        opcode[0] != 0x48 || opcode[1] != 0x8B || opcode[2] != 0x0D) return 0;
                    const uintptr_t root = mem::ResolveRipAt(instruction, 7);
                    return info_keys_detail::ModuleAddress(root, sizeof(uintptr_t)) ? root : 0;
                }
            }
            TableHunt hunt{ name, indirect, 0 };
            mem::FindPatternIf(indirect ? kSig_MovR8Rip : kSig_LeaR8Rip, &IsTableRef, &hunt);
            if (hunt.fn)
            {
                for (uintptr_t p = hunt.fn; p + 7 <= hunt.fn + 0x60; ++p)
                {
                    __try
                    {
                        const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
                        if (b[0] == 0x48 && b[1] == 0x8B && ((b[2] & 0xC7) == 0x05))
                        {
                            uintptr_t g = mem::ResolveRipAt(p, 7);
                            if (g >= kMinPointer)
                            {
                                LOG_OK("inventory: table '%s' resolved via string-anchor -> %p",
                                       name, reinterpret_cast<void*>(g));
                                return g;
                            }
                        }
                    }
                    __except (EXCEPTION_EXECUTE_HANDLER) {}
                }
            }

            // Fallback for TU 2.00.01 (PE 1.0.0.2625 / 1.0.0.2658)
            uintptr_t gameBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
            const uint16_t revision = core::GetGameVersion().revision;
            if (revision >= 2625 && revision < 3400)
            {
                if (_stricmp(name, "WantedInfo") == 0)
                {
                    uintptr_t g = gameBase + 0x6350EE8;
                    LOG_OK("inventory: table 'WantedInfo' resolved via TU 2.00 fallback -> %p", reinterpret_cast<void*>(g));
                    return g;
                }
                if (_stricmp(name, "tribeinfo") == 0)
                {
                    uintptr_t g = gameBase + 0x63307A8;
                    LOG_OK("inventory: table 'tribeinfo' resolved via TU 2.00 fallback -> %p", reinterpret_cast<void*>(g));
                    return g;
                }
            }

            return 0;
        }

        void EnsureTablesResolved()
        {
            static bool s_resolved = false;
            if (s_resolved) return;
            s_resolved = true;

            if (!g_itemTableGlobal)
                g_itemTableGlobal = FindTableGlobal(kStr_ItemInfoTable);
            if (!g_grpTableGlobal)
                g_grpTableGlobal = FindTableGlobal(kStr_ItemGroupInfoTable);
            if (!g_strTableGlobal)
                g_strTableGlobal = FindTableGlobal(kStr_StringInfoTable);
            if (!g_invTableGlobal)
                g_invTableGlobal = FindTableGlobal(kStr_InventoryInfoTable, /*indirect=*/true);
            if (!g_locMgrGlobal)
            {
                uintptr_t locGet = mem::FindPattern(kSig_LocStringGet);
                if (!locGet) locGet = mem::FindPattern(kSig_LocStringGet_Alt1);
                if (!locGet) locGet = mem::FindPattern(kSig_LocStringGet_Alt2);
                if (!locGet) locGet = mem::FindPattern(kSig_LocStringGet_Legacy);
                if (locGet)
                {
                    for (uintptr_t p = locGet; p + 7 <= locGet + 0x30; ++p)
                    {
                        const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
                        if (b[0] == 0x48 && b[1] == 0x8B && ((b[2] & 0xC7) == 0x05))
                        {
                            uintptr_t g = mem::ResolveRipAt(p, 7);
                            if (g >= kMinPointer)
                            {
                                g_locMgrGlobal = g;
                                break;
                            }
                        }
                    }
                }
            }
        }

        // BEGIN PE4014 No Bounty
        // Contracts and native control flow: work/no-bounty-native-evidence.md.
        using ClearBounty4014_t = void*(__fastcall*)(void*, void*, uint16_t, uint8_t);
        using CanRegisterBounty4014_t = uint8_t(__fastcall*)(void*, void*, void*, uint64_t, uint8_t, uint64_t);
        ClearBounty4014_t g_clearBounty4014 = nullptr;
        CanRegisterBounty4014_t oCanRegisterBounty4014 = nullptr;
        uintptr_t g_bountyServerVtable4014 = 0, g_bountyFactionGlobal4014 = 0;
        uintptr_t g_bountyRegisterReturn4014 = 0;

        bool CurrentBountyOwner4014(uintptr_t component)
        {
            const uintptr_t owner = Player::GetControlledOwner();
            uintptr_t sub = 0, comp = 0, back = 0, type = 0;
            uintptr_t root = 0, manager = 0, data = 0;
            uint32_t count = 0;
            if (!component || !g_bountyServerVtable4014 || !IsLiveCharacter(owner) ||
                !ReadPtr(owner + kOff_Owner_Actor, &sub) ||
                !ReadPtr(sub + 0x120, &comp) || comp != component ||
                !ReadPtr(comp, &type) || type != g_bountyServerVtable4014 ||
                !ReadPtr(comp + 8, &back) || back != owner ||
                !ReadPtr(Player::GetCharMgrGlobal(), &root) || !ReadPtr(root, &manager) ||
                !ReadPtr(manager + kOff_CharMgr_ListData, &data) ||
                !Read32(manager + kOff_CharMgr_ListCount, &count) || !count || count > kCharList_MaxCount)
                return false;
            for (uint32_t i = 0; i < count; ++i)
            {
                uintptr_t entry = 0;
                if (!ReadPtr(data + uintptr_t{i} * 8, &entry)) return false;
                if (entry == owner) return owner == Player::GetControlledOwner();
            }
            return false;
        }

        uint8_t __fastcall hkCanRegisterBounty4014(void* component, void* actorA, void* actorB,
                                                  uint64_t context, uint8_t kind, uint64_t cutoff)
        {
            // Only the proven crime producer's boolean prerequisite. FALSE
            // takes its native exit before record, score or packet creation.
            // Client replication, losses, clear and other actors remain native.
            if (State::Get().noBounty &&
                reinterpret_cast<uintptr_t>(_ReturnAddress()) == g_bountyRegisterReturn4014 &&
                CurrentBountyOwner4014(reinterpret_cast<uintptr_t>(component))) return 0;
            return oCanRegisterBounty4014(component, actorA, actorB, context, kind, cutoff);
        }

        struct BountyBinding4014
        {
            uintptr_t owner = 0, component = 0, ledger = 0, transient = 0, table = 0, definition = 0;
            uintptr_t root = 0, manager = 0, data = 0;
            uint16_t faction = 0xFFFF;
            uint32_t key = 0;
            bool Same(const BountyBinding4014& b) const
            {
                return owner == b.owner && component == b.component && ledger == b.ledger &&
                    transient == b.transient && table == b.table && definition == b.definition &&
                    root == b.root && manager == b.manager && data == b.data &&
                    faction == b.faction && key == b.key;
            }
        };
        BountyBinding4014 g_bountyAttempt4014{};

        bool ReadBountyBinding4014(BountyBinding4014& out, bool& active)
        {
            out = {}; active = false;
            if (!g_clearBounty4014 || !oCanRegisterBounty4014 || !g_bountyFactionGlobal4014) return false;
            BountyBinding4014 b{};
            uintptr_t sub = 0;
            uint32_t count = 0, capacity = 0, transientCount = 0, transientCapacity = 0;
            uint8_t phase = 0, deferred = 7;
            uint64_t amount = 0;
            b.owner = Player::GetControlledOwner();
            if (!ReadPtr(b.owner + kOff_Owner_Actor, &sub) || !ReadPtr(sub + 0x120, &b.component) ||
                !CurrentBountyOwner4014(b.component) ||
                !Read16(b.component + 0x28, &b.faction) || b.faction == 0xFFFF ||
                !ReadPtr(g_bountyFactionGlobal4014, &b.table) || b.table < kMinPointer ||
                !ReadPtr(b.component + 0x30, &b.ledger) ||
                !Read32(b.component + 0x38, &count) || !Read32(b.component + 0x3C, &capacity) ||
                !ReadPtr(Player::GetCharMgrGlobal(), &b.root) || !ReadPtr(b.root, &b.manager) ||
                !ReadPtr(b.manager + kOff_CharMgr_ListData, &b.data) ||
                count > capacity || capacity > 4096 || (count && b.ledger < kMinPointer) ||
                !ReadPtr(b.component + 0x40, &b.transient) ||
                !Read32(b.component + 0x48, &transientCount) || !Read32(b.component + 0x4C, &transientCapacity) ||
                transientCount > transientCapacity || transientCapacity > 4096 ||
                (transientCount && b.transient < kMinPointer) ||
                !Read8(b.component + 0x18, &phase) || !Read8(b.component + 0x60, &deferred) ||
                !Read64(b.component + 0x68, &amount)) return false;
            InfoTableView factions{};
            if (!ReadInfoTable(b.table, factions, true)) return false;
            b.definition = factions.Row(b.faction);
            if (!Read32(b.definition, &b.key)) return false;
            active = transientCount != 0 || phase != 0 || deferred != 7 || amount != 0;
            for (uint32_t i = 0; i < count; ++i)
            {
                uint32_t key = 0;
                if (!Read32(b.ledger + uintptr_t{i} * 0x40 + 0x28, &key)) return false;
                if (key == b.key) active = true;
            }
            if (!CurrentBountyOwner4014(b.component)) return false;
            out = b;
            return true;
        }

        bool TickBounty4014(bool enabled)
        {
            if (!enabled) { g_bountyAttempt4014 = {}; return true; }
            if (!Player::Ready()) { g_bountyAttempt4014 = {}; return false; }
            // Native forgiveness runs on the movement-thread pump. The idle
            // binding pass uses only guarded native-layout data reads.
            BountyBinding4014 binding{}; bool active = false;
            if (!ReadBountyBinding4014(binding, active)) { g_bountyAttempt4014 = {}; return false; }
            if (!active) return true;
            if (binding.Same(g_bountyAttempt4014) || Inventory::IsTransactionActive()) return false;
            // Native clear publishes PacketA16 via TLS+0x260; never mutate server
            // bounty state or switch realm on a thread without notification context.
            if (!Inventory::HasNotificationContext()) return false;
            RealmState previous{};
            if (!Inventory::SwitchRealm(1, previous)) return false;
            bool success = false;
            __try
            {
                __try
                {
                    BountyBinding4014 current{}; bool currentActive = false;
                    if (ReadBountyBinding4014(current, currentActive) && currentActive && current.Same(binding))
                    {
                        // One native attempt per validated binding/enable. An
                        // error or SEH fault is not retried blindly every frame.
                        g_bountyAttempt4014 = binding;
                        alignas(8) uint32_t status[4] = { 0xFFFFFFFF, 0, 0, 0 };
                        void* result = g_clearBounty4014(reinterpret_cast<void*>(binding.component),
                                                       status, binding.faction, 0);
                        BountyBinding4014 after{}; bool stillActive = true;
                        success = result == status && status[0] == 0 &&
                            ReadBountyBinding4014(after, stillActive) && !stillActive &&
                            after.owner == binding.owner && after.component == binding.component &&
                            after.faction == binding.faction && after.key == binding.key;
                        if (success) LOG_OK("world: current-faction bounty cleared by native forgiveness and notification.");
                        else LOG_WARN("world: native bounty clear failed verification; no automatic native retry for this binding.");
                    }
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                    LOG_WARN("world: native bounty operation faulted; no automatic native retry for this binding.");
                }
            }
            __finally { if (!Inventory::RestoreRealm(previous)) success = false; }
            return success;
        }
        // END PE4014 No Bounty

        using ServerBountyTick4014_t = void(__fastcall*)(void* component);
        ServerBountyTick4014_t oServerBountyTick4014 = nullptr;
        void* g_bountyServerTickTarget4014 = nullptr;
        std::atomic<ULONGLONG> g_bountyServerClearBackoffUntil{ 0 };
        std::atomic<bool> g_bountyServerWasEnabled{ false };

        void ClearAllBountiesOnServerThread4014(uintptr_t component)
        {
            if (!component || !g_clearBounty4014 || !g_bountyFactionGlobal4014) return;
            if (Inventory::IsTransactionActive() || !Inventory::HasNotificationContext()) return;
            if (!CurrentBountyOwner4014(component)) return;

            uintptr_t ledger = 0, transient = 0, table = 0;
            uint32_t count = 0, capacity = 0, transientCount = 0, transientCapacity = 0;
            uint8_t phase = 0, deferred = 7;
            uint64_t amount = 0;
            uint16_t currentFaction = 0xFFFF;
            if (!ReadPtr(component + 0x30, &ledger) ||
                !Read32(component + 0x38, &count) || !Read32(component + 0x3C, &capacity) ||
                count > capacity || capacity > 4096 || (count && ledger < kMinPointer) ||
                !ReadPtr(component + 0x40, &transient) ||
                !Read32(component + 0x48, &transientCount) || !Read32(component + 0x4C, &transientCapacity) ||
                transientCount > transientCapacity || transientCapacity > 4096 ||
                (transientCount && transient < kMinPointer) ||
                !Read8(component + 0x18, &phase) || !Read8(component + 0x60, &deferred) ||
                !Read64(component + 0x68, &amount) || !Read16(component + 0x28, &currentFaction))
                return;

            const bool anyActive = (count != 0 || transientCount != 0 || phase != 0 || deferred != 7 || amount != 0);
            if (!anyActive)
            {
                g_bountyServerClearBackoffUntil.store(0, std::memory_order_relaxed);
                return;
            }

            const ULONGLONG now = GetTickCount64();
            if (now < g_bountyServerClearBackoffUntil.load(std::memory_order_relaxed))
                return;

            if (!ReadPtr(g_bountyFactionGlobal4014, &table) || table < kMinPointer) return;
            InfoTableView factions{};
            if (!ReadInfoTable(table, factions, true) || !factions.count || factions.count > 4096) return;

            uint16_t rowsToClear[16]{};
            int rowCount = 0;
            auto addRow = [&](uint16_t row) {
                if (row == 0xFFFF || row >= factions.count || !factions.Row(row) || rowCount >= 16) return;
                for (int i = 0; i < rowCount; ++i)
                    if (rowsToClear[i] == row) return;
                rowsToClear[rowCount++] = row;
            };

            // Collect every active faction in the persistent ledger (handles fleeing across region borders).
            for (uint32_t i = 0; i < count; ++i)
            {
                uint32_t key = 0;
                if (!Read32(ledger + uintptr_t{i} * 0x40 + 0x28, &key) || !key) continue;
                for (uint32_t r = 0; r < factions.count; ++r)
                {
                    const uintptr_t def = factions.Row(r);
                    uint32_t defKey = 0;
                    if (def && Read32(def, &defKey) && defKey == key)
                    {
                        addRow(static_cast<uint16_t>(r));
                        break;
                    }
                }
            }
            addRow(currentFaction);
            if (rowCount == 0) return;

            uint8_t heapVal = 0xFF;
            RealmHeapFlagAddr(&heapVal);
            RealmState previous{};
            bool switched = false;
            if (heapVal != 1)
            {
                if (!Inventory::SwitchRealm(1, previous)) return;
                switched = true;
            }

            int cleared = 0;
            bool hadError = false;
            __try
            {
                for (int i = 0; i < rowCount; ++i)
                {
                    if (!CurrentBountyOwner4014(component)) { hadError = true; break; }
                    __try
                    {
                        alignas(8) uint32_t status[4] = { 0xFFFFFFFF, 0, 0, 0 };
                        void* result = g_clearBounty4014(reinterpret_cast<void*>(component),
                                                         status, rowsToClear[i], 0);
                        if (result == status && status[0] == 0)
                            ++cleared;
                        else
                            hadError = true;
                    }
                    __except (EXCEPTION_EXECUTE_HANDLER)
                    {
                        hadError = true;
                        break;
                    }
                }
            }
            __finally
            {
                if (switched)
                    Inventory::RestoreRealm(previous);
            }

            if (cleared > 0)
            {
                LOG_OK("world: server-thread No Bounty cleared %d faction(s) and published HUD/guard reset.", cleared);
            }
            if (hadError)
            {
                g_bountyServerClearBackoffUntil.store(now + 2000ULL, std::memory_order_relaxed);
                LOG_WARN("world: server-thread No Bounty clear reported error/fault; backing off 2s.");
            }
        }

        void __fastcall hkServerBountyTick4014(void* component)
        {
            if (oServerBountyTick4014)
                oServerBountyTick4014(component);

            const bool enabled = State::Get().noBounty;
            const bool wasEnabled = g_bountyServerWasEnabled.exchange(enabled, std::memory_order_acq_rel);
            if (!enabled)
            {
                g_bountyServerClearBackoffUntil.store(0, std::memory_order_relaxed);
                return;
            }
            if (!wasEnabled)
                g_bountyServerClearBackoffUntil.store(0, std::memory_order_relaxed);
            if (component)
                ClearAllBountiesOnServerThread4014(reinterpret_cast<uintptr_t>(component));
        }

        void* g_bountyRegisterTarget4014 = nullptr;
        bool InstallBounty4014()
        {
            const uintptr_t clear = mem::FindPattern(kSig_BountyClear4014);
            const uintptr_t clearCaller = mem::FindPattern(kSig_BountyClearCaller4014);
            const uintptr_t type = mem::FindPattern(kSig_BountyServerType4014);
            const uintptr_t faction = mem::FindPattern(kSig_BountyFaction4014);
            const uintptr_t predicate = mem::FindPattern(kSig_BountyRegister4014);
            const uintptr_t caller = mem::FindPattern(kSig_BountyRegisterCaller4014);
            if (!clear || !clearCaller || !type || !faction || !predicate || !caller ||
                mem::CountMatches(kSig_BountyClear4014) != 1 ||
                mem::CountMatches(kSig_BountyClearCaller4014) != 1 ||
                mem::CountMatches(kSig_BountyServerType4014) != 1 ||
                mem::CountMatches(kSig_BountyFaction4014) != 1 ||
                mem::CountMatches(kSig_BountyRegister4014) != 1 ||
                mem::CountMatches(kSig_BountyRegisterCaller4014) != 1 ||
                mem::ResolveCall(clearCaller + 0x22) != clear ||
                mem::ResolveCall(caller + 0x27) != predicate)
            {
                LOG_WARN("world: native No Bounty profile unavailable; no partial clear or global evaluator override enabled.");
                return false;
            }
            g_clearBounty4014 = reinterpret_cast<ClearBounty4014_t>(clear);
            g_bountyServerVtable4014 = mem::ResolveRipAt(type, 7);
            g_bountyFactionGlobal4014 = mem::ResolveRipAt(faction + 0x10, 7);
            g_bountyRegisterReturn4014 = caller + 0x2C;
            g_bountyRegisterTarget4014 = reinterpret_cast<void*>(predicate);
            // Publish every native dependency and the original before enable.
            const MH_STATUS created = MH_CreateHook(g_bountyRegisterTarget4014,
                reinterpret_cast<void*>(&hkCanRegisterBounty4014), reinterpret_cast<void**>(&oCanRegisterBounty4014));
            if (created == MH_OK && MH_EnableHook(g_bountyRegisterTarget4014) == MH_OK)
            {
                // Hook ServerBountyComponent::vtable+0x140 tick so active bounties clear on the
                // genuine server thread (TLS+0x1FB == 1, TLS+0x260 != 0) with full PacketA16 HUD sync.
                if (mem::CountMatches(kSig_BountyServerTick4014, 2) == 1)
                {
                    const uintptr_t tickAddr = mem::FindPattern(kSig_BountyServerTick4014);
                    if (tickAddr)
                    {
                        void* tickTarget = reinterpret_cast<void*>(tickAddr);
                        const MH_STATUS tCreated = MH_CreateHook(tickTarget,
                            reinterpret_cast<void*>(&hkServerBountyTick4014),
                            reinterpret_cast<void**>(&oServerBountyTick4014));
                        if (tCreated == MH_OK && MH_EnableHook(tickTarget) == MH_OK)
                        {
                            g_bountyServerTickTarget4014 = tickTarget;
                            LOG_OK("world: server-thread No Bounty clear hook installed @ %p.", tickTarget);
                        }
                        else if (tCreated == MH_OK)
                        {
                            MH_RemoveHook(tickTarget);
                            oServerBountyTick4014 = nullptr;
                        }
                    }
                }
                LOG_OK("world: native current-faction forgiveness and local crime prerequisite installed.");
                return true;
            }
            if (created == MH_OK) MH_RemoveHook(g_bountyRegisterTarget4014);
            g_bountyRegisterTarget4014 = nullptr;
            oCanRegisterBounty4014 = nullptr; g_clearBounty4014 = nullptr;
            g_bountyServerVtable4014 = g_bountyFactionGlobal4014 = g_bountyRegisterReturn4014 = 0;
            LOG_WARN("world: native No Bounty hook failed; forgiveness disabled with it.");
            return false;
        }

        using EvaluateCrimeWantedState_t = uint8_t(__fastcall*)(void* wantedMgr, uint64_t cutoff);
        EvaluateCrimeWantedState_t oEvaluateCrimeWantedState = nullptr;
        void* g_evalWantedTarget = nullptr;

        uint8_t __fastcall hkEvaluateCrimeWantedState(void* wantedMgr, uint64_t cutoff)
        {
            const State& st = State::Get();
            if (st.noBounty)
            {
                // 7 = eWantedState_None (completely blocks Witness, Suspect, Assault, and Pursuit)
                return 7;
            }
            return oEvaluateCrimeWantedState ? oEvaluateCrimeWantedState(wantedMgr, cutoff) : 0;
        }

        // REMOVED (v1.4.5): RegisterCrimeEvent hook was misidentified.
        // The function at CrimsonDesert.exe+0x1E4F170 receives a 64-bit C-string
        // pointer in RDX (crime name), not a uint32_t crimeId. The compiled
        // wrapper truncated the pointer (mov esi,edx / mov edx,esi), causing
        // read access violation at 0x1E4F217 during world loading when the
        // engine dereferenced the truncated pointer.
        //
        // This function is called during ordinary world loading (not just crime),
        // so suppressing it with No Bounty OFF still crashes. The separate
        // wanted-state evaluator and WantedInfo bounty-price handling remain
        // unchanged and provide the No Bounty feature without this hook.
    }




    bool Inventory::Install()
    {
        if (!InventoryWritesAllowed()) return false;
        if (ModernInfo()) InstallBounty4014();
        else mem::InstallHook("world: evaluate-wanted-state", kSig_EvaluateCrimeWantedState,
                              "Legacy crime aggregate override disabled",
                              &hkEvaluateCrimeWantedState, &oEvaluateCrimeWantedState, &g_evalWantedTarget, 0);

        // REMOVED (v1.4.5): register-crime-event hook misidentified the target
        // function signature (uint32_t vs const char*), causing pointer truncation
        // and crash at 0x1E4F217 during world loading. It remains disabled.

        // On 4014 the legacy quantity bytes identify an NPC relationship
        // getter (owner+0x68 -> +0x140), not an inventory accessor. Holder
        // capture already comes from the validated controlled-owner walk.
        if (core::GetGameVersion().revision >= 4014)
        {
            LOG("inventory: legacy item-count hook skipped (4014 target is NPC relationship lookup).");
        }
        else if (!mem::InstallHook("inventory: item-count accessor", kSig_InvGetItemQty, nullptr,
                                   &hkGetItemQty, &oGetItemQty, &g_qtyTarget, 4))
        {
            if (!mem::InstallHook("inventory: item-count accessor legacy", kSig_InvGetItemQty_Legacy,
                                  core::GetGameVersion().revision >= 3400
                                      ? nullptr
                                      : "holder capture uses the controlled character",
                                  &hkGetItemQty, &oGetItemQty, &g_qtyTarget, 4) &&
                core::GetGameVersion().revision < 3400)
                return false;
        }

        uintptr_t gameBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        // Legacy money display hooks: only valid on TU 1.18.02 (PE rev < 2625).
        // On TU 2.00+ these offsets point to arbitrary/invalid code - skip them.
        if (core::GetGameVersion().revision < 2625)
        {
            MH_CreateHook(reinterpret_cast<void*>(gameBase + 0x16077B0), hkGetMoney1, reinterpret_cast<void**>(&oGetMoney1));
            MH_CreateHook(reinterpret_cast<void*>(gameBase + 0x16078C0), hkGetMoney2, reinterpret_cast<void**>(&oGetMoney2));
            MH_CreateHook(reinterpret_cast<void*>(gameBase + 0x16081D0), hkGetMoney3, reinterpret_cast<void**>(&oGetMoney3));
        }
        else
        {
            LOG("inventory: legacy money hooks skipped (TU 2.00+, offsets no longer valid).");
        }

        const char* holderSig = core::GetGameVersion().revision >= 4014
            ? kSig_InvGetHolder_TU207 : kSig_InvGetHolder;
        const uintptr_t holderAddr = mem::CountMatches(holderSig, 2) == 1
            ? mem::FindPattern(holderSig) : 0;
        if (holderAddr)
            oGetHolder = reinterpret_cast<GetHolder_t>(holderAddr);
        else if (core::GetGameVersion().revision < 3400)
        {
            LOG_ERR("inventory: holder resolver signature NOT FOUND - inventory disabled.");
            return false;
        }
        else
        {
            // TU 2.04+ resolves the controlled owner's holder through the
            // validated player path; the legacy container resolver is unused.
            LOG("inventory: legacy holder resolver unavailable; using the modern owner walk.");
        }

        // --- Add-item primitives (all optional: without any one of them Add
        // Item is refused, and every other inventory feature still works).
        // These are CALLED, not hooked. The insert planner is oHolderInsert,
        // resolved by the hook above - same function.
        static const char* kCtorSigs[] = {
            kSig_TrItemValueCtor,
            "48 89 5C 24 ? 48 89 4C 24 ? 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC ? 4C 8B",
            "48 89 5C 24 ? 48 89 4C 24 ? 55 56 57 41 54 41 55 41 56 41 57 48 8B EC",
            "48 89 5C 24 ? 48 89 4C 24 ? 55 56 57 41 54 41 55 41 56 41 57 48 83 EC",
            "48 89 5C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B D9 48 8B 09",
            "48 89 5C 24 ? 55 56 57 41 54 41 55 41 56 41 57 48 83 EC",
        };
        if (core::GetGameVersion().revision >= 4014)
        {
            const auto ctor = mem::FindAllMatches(kSig_TrItemValueCtor_TU207, 2);
            if (ctor.size() == 1)
                oItemValueCtor = reinterpret_cast<ItemValueCtor_t>(ctor[0]);
        }
        for (const char* sig : kCtorSigs)
        {
            if (core::GetGameVersion().revision >= 4014) break; // only the verified typed ctor on TU2.07
            const uintptr_t addr = mem::FindPattern(sig);
            const size_t matches = mem::CountMatches(sig, 4);
            if (addr && (matches == 1 || matches == 2))
            {
                oItemValueCtor = reinterpret_cast<ItemValueCtor_t>(addr);
                LOG_OK("inventory: TrItemValue native ctor resolved at %p (matches=%zu)", reinterpret_cast<void*>(addr), matches);
                break;
            }
        }
        if (!oItemValueCtor)
        {
            LOG("inventory: using synthetic TrItemValue constructor for cross-version compatibility.");
        }

        uintptr_t commitAddr = mem::FindPattern(kSig_InvCommitPlacement);
        if (!commitAddr)
            commitAddr = mem::FindPattern(kSig_InvCommitPlacement_Legacy);
        const uintptr_t freeAddr   = mem::FindPattern(kSig_InvFreePlacements);
        const uintptr_t dtorAddr   = mem::FindPattern(kSig_TrItemValueDtor);

        if (commitAddr) oCommitPlacement = reinterpret_cast<CommitPlacement_t>(commitAddr);
        if (freeAddr)   oFreePlacements  = reinterpret_cast<FreePlacements_t>(freeAddr);
        if (dtorAddr)   oItemValueDtor   = reinterpret_cast<ItemValueDtor_t>(dtorAddr);
        if (core::GetGameVersion().revision >= 4014)
        {
            oCommitPlacement = nullptr;
            oFreePlacements = nullptr;
            const auto recipe = mem::FindAllMatches(kSig_AddItemRecipe_TU207, 2);
            if (recipe.size() == 1)
            {
                const uintptr_t a = recipe[0];
                oHolderInsert = reinterpret_cast<HolderInsert_t>(mem::ResolveCall(a + kOff_AddItemRecipe207_Plan));
                oCommitPlacement207 = reinterpret_cast<CommitPlacement207_t>(mem::ResolveCall(a + kOff_AddItemRecipe207_Commit));
                oHolderPlacementFlag = reinterpret_cast<HolderPlacementFlag_t>(mem::ResolveCall(a + kOff_AddItemRecipe207_Flag));
                oBucketTypeForItem = reinterpret_cast<BucketTypeForItem_t>(mem::ResolveCall(a + kOff_AddItemRecipe207_Bucket));
                oFreePlacements = reinterpret_cast<FreePlacements_t>(mem::ResolveCall(a + kOff_AddItemRecipe207_Free));
                oItemValueDtor = reinterpret_cast<ItemValueDtor_t>(mem::ResolveCall(a + kOff_AddItemRecipe207_Dtor));
                if (oHolderInsert && oCommitPlacement207 && oHolderPlacementFlag && oBucketTypeForItem &&
                    oFreePlacements && oItemValueDtor)
                {
                    void* target = reinterpret_cast<void*>(oHolderInsert);
                    void* original = nullptr;
                    if (MH_CreateHook(target, reinterpret_cast<void*>(&hkHolderInsert), &original) == MH_OK)
                    {
                        // Publish the original before another thread can enter the detour.
                        oHolderInsert = reinterpret_cast<HolderInsert_t>(original);
                        if (MH_EnableHook(target) == MH_OK)
                            g_insTarget = target;
                        else
                        {
                            MH_RemoveHook(target);
                            oHolderInsert = reinterpret_cast<HolderInsert_t>(target);
                        }
                    }
                    LOG_OK("inventory: TU2.07 native add-item recipe resolved @ %p.", reinterpret_cast<void*>(a));
                    ResolveItemInfoLazyLoader();
                }
            }
            else LOG_WARN("inventory: TU2.07 add-item recipe not unique (%zu) - native Add Item disabled.", recipe.size());
        }
        else if (core::GetGameVersion().revision >= 3400)
        {
            oFreePlacements = nullptr;
            const auto recipe = mem::FindAllMatches(kSig_AddItemRecipe, 2);
            if (recipe.size() == 1)
            {
                const uintptr_t a = recipe[0];
                oHolderInsert     = reinterpret_cast<HolderInsert_t>(mem::ResolveCall(a + kOff_AddItemRecipe_Plan));
                oCommitPlacement4 = reinterpret_cast<CommitPlacement4_t>(mem::ResolveCall(a + kOff_AddItemRecipe_Commit));
                oFreePlacements   = reinterpret_cast<FreePlacements_t>(mem::ResolveCall(a + kOff_AddItemRecipe_Free));
                oItemValueDtor    = reinterpret_cast<ItemValueDtor_t>(mem::ResolveCall(a + kOff_AddItemRecipe_Dtor));
                LOG_OK("inventory: native add-item recipe resolved @ %p.", reinterpret_cast<void*>(a));
                void* target = reinterpret_cast<void*>(oCommitPlacement4);
                void* original = nullptr;
                if (MH_CreateHook(target, reinterpret_cast<void*>(&hkCommitPlacement4), &original) == MH_OK &&
                    MH_EnableHook(target) == MH_OK)
                {
                    oCommitPlacement4 = reinterpret_cast<CommitPlacement4_t>(original);
                    g_commitPlacementTarget = target;
                }

                else
                    LOG_WARN("inventory: placement commit hook failed - server holder may stay unresolved.");
            }


            else
            {
                oCommitPlacement = nullptr; // refuses Add Item
                LOG_WARN("inventory: add-item recipe anchor not unique (%zu) - Add Item disabled.", recipe.size());
            }
        }
        // The TEB lookup for the realm flag. Deliberately NtQueryInformationThread
        // rather than a hand-rolled `mov rax, gs:[30h]` stub: that was tried and
        // fails (bogus TEB, then an access violation on the second call - almost
        // certainly CFG rejecting an indirect call into our own page).
        if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
            oNtQueryInfoThread = reinterpret_cast<NtQueryInformationThread_t>(
                GetProcAddress(ntdll, "NtQueryInformationThread"));
        if ((!oCommitPlacement && !oCommitPlacement4 && !oCommitPlacement207) || !oFreePlacements || !oNtQueryInfoThread)
            LOG_WARN("inventory: add-item path incomplete (commit=%d free=%d teb=%d)"
                     " - Add Item will be refused.",
                     oCommitPlacement ? 1 : 0, oFreePlacements ? 1 : 0,
                     oNtQueryInfoThread ? 1 : 0);

        if (!g_candLockInit)
        {
            InitializeCriticalSection(&g_candLock);
            g_candLockInit = true;
        }
        if (!g_capLockInit)
        {
            InitializeCriticalSection(&g_capLock);
            g_capLockInit = true;
        }

        // The game's own slot-expansion setter, HOOKED rather than just
        // resolved: the engine re-stamps every storage's VANILLA expansion
        // through it on ordinary inventory events, in both realms (see
        // hkSetExpandSlots20202) - substituting the count inside those
        // re-stamps is what makes Slot Size stable. Installed after the
        // capture lock it uses. Our own applies/restores go through the
        // trampoline. If the hook cannot be installed, ApplySlotCapToHolder
        // falls back to direct bucket expansion seamlessly.
        // TU 2.02 uses the 4-arg convention (kSig_InvSetExpandSlots, unique
        // @ 0x1420801E0). Only if that sig finds nothing at all do we try the
        // 5-arg legacy setter (TU <=2.01) - on 2.02 the legacy sigs either
        // miss or, worse, land on an unrelated function, so they must never
        // be tried while the 2.02 sig resolves.
        if (!mem::InstallHook("inventory: slot-expansion setter", kSig_InvSetExpandSlots, "",
                              &hkSetExpandSlots20202, &oSetExpandSlots20202, &g_expandTarget, 4))
        {
            const uintptr_t expandAddr = mem::FindPattern(kSig_InvSetExpandSlots);
            if (expandAddr)
            {
                oSetExpandSlots20202 = reinterpret_cast<SetExpandSlots_20202_t>(expandAddr);
            }
            else if (!mem::InstallHook("inventory: slot-expansion setter (legacy)",
                                       kSig_InvSetExpandSlots_Legacy,
                                       "direct bucket slot expansion active",
                                       &hkSetExpandSlots, &oSetExpandSlots, &g_expandTarget, 4))
            {
                const uintptr_t legacyAddr = mem::FindPattern(kSig_InvSetExpandSlots_Legacy);
                if (legacyAddr)
                {
                    oSetExpandSlots = reinterpret_cast<SetExpandSlots_t>(legacyAddr);
                }
                else
                {
                    LOG("inventory: slot-expansion setter hook not available - direct bucket slot expansion active.");
                }
            }
        }

        // TU2.07 captures containers through the recipe planner above. The old
        // transaction signatures are not part of that native capture contract.
        if (core::GetGameVersion().revision >= 4014)
        {
            if (!g_insTarget)
                LOG_WARN("inventory: TU2.07 planner capture hook unavailable - "
                         "authority holder must be resolved independently.");
            else if (!oGetHolder)
                LOG_WARN("inventory: TU2.07 planner capture has no holder resolver - "
                         "authority holder must be resolved independently.");
            else
                LOG("inventory: TU2.07 planner capture installed; "
                    "quantity edits still require a validated authority holder.");
        }
        else
        {
            // Legacy load-time capture records authority holders before the
            // client container exists; keep its primary/fallback selection.
            if (!mem::InstallHook("inventory: transaction commit", kSig_InvCommit, "",
                                  &hkCommit, &oCommit, &g_commitTarget, 4))
            {
                mem::InstallHook("inventory: transaction commit (legacy)", kSig_InvCommit_Legacy,
                                 "quantity edits will not persist (revert on reconcile)",
                                 &hkCommit, &oCommit, &g_commitTarget, 4);
            }
        }

        // Secondary capture path: fires on a real add/drop/buy, not at load.
        // Catches containers that only appear later (e.g. character swap).
        // TU 2.04: not hooked (the legacy signature lands on an unrelated equipment
        // function); the planner comes from kSig_AddItemRecipe and is called directly.
        if (core::GetGameVersion().revision < 3400 &&
            !mem::InstallHook("inventory: holder-insert", kSig_InvHolderInsert, nullptr,
                              &hkHolderInsert, &oHolderInsert, &g_insTarget, 2))
        {
            if (!mem::InstallHook("inventory: holder-insert (TU 2.00)", kSig_InvHolderInsert_TU200, nullptr,
                                  &hkHolderInsert, &oHolderInsert, &g_insTarget, 2))
            {
                mem::InstallHook("inventory: holder-insert legacy", kSig_InvHolderInsert_Legacy,
                                 "server holder relies on the commit hook alone",
                                 &hkHolderInsert, &oHolderInsert, &g_insTarget, 2);
            }
        }

        // Durable container walk (optional but preferred - without it the
        // list only appears once the game happens to query an item count,
        // which is hit-or-miss at load).
        const uintptr_t globAnchor = mem::FindPattern(kSig_InvCoreGlobal);
        if (globAnchor)
        {
            g_coreGlobal = mem::ResolveRipAt(globAnchor + kOff_InvCoreGlobal_Mov, 7);
            LOG_OK("inventory: core global resolved at 0x%p (anchor 0x%p)", reinterpret_cast<void*>(g_coreGlobal), reinterpret_cast<void*>(globAnchor));
        }
        else
        {
            const uintptr_t legAnchor = mem::FindPattern(kSig_InvCoreGlobal_Legacy);
            if (legAnchor)
            {
                g_coreGlobal = mem::ResolveRipAt(legAnchor + kOff_InvCoreGlobal_Mov_Legacy, 7);
                LOG_OK("inventory: core global resolved via legacy anchor at 0x%p", reinterpret_cast<void*>(g_coreGlobal));
            }
            else
            {
                LOG_WARN("inventory: core global anchor NOT FOUND");
            }
        }

        // Item defs (optional - resolved lazily when inventory is opened).
        g_itemTableGlobal = FindTableGlobal(kStr_ItemInfoTable);

        // TU 2.02 wearer identity comes from native CharacterInfo, not equipment.
        // This resolves the table address once; callers only read resident rows.
        if (core::GetGameVersion().revision < 3400 || ModernInfo())
            g_characterTableGlobal = FindTableGlobal("characterinfo");

        // The category tree (optional - without it everything lands in one group).
        g_grpTableGlobal = FindTableGlobal(kStr_ItemGroupInfoTable);

        // Icon sprite names (optional - for item sprite rendering).
        g_strTableGlobal = FindTableGlobal(kStr_StringInfoTable);

        // Storage names (optional - labelled by engine key or custom text).
        g_invTableGlobal = FindTableGlobal(kStr_InventoryInfoTable, /*indirect=*/true);

        // Real localised names (optional - falls back to prettified keys).
        const uintptr_t locGet = mem::FindPattern(kSig_LocStringGet);
        if (locGet)
            g_locMgrGlobal = mem::ResolveRipAt(locGet + kOff_LocGet_MovGlobal, 7);

        return true;
    }

    void Inventory::Remove()
    {
        // Leave the tables as vanilla found them on unload, same as World does
        // for Game Speed.
        if (g_stackApplied) { SetAllMaxStackSizes(false, 0); g_stackApplied = false; }
        if (g_slotApplied)  { SetAllSlotSizes(false, 0);     g_slotApplied  = false; }

        mem::RemoveHook(&g_qtyTarget);
        if (g_commitPlacementTarget)
        {
            MH_DisableHook(g_commitPlacementTarget);
            MH_RemoveHook(g_commitPlacementTarget);
            g_commitPlacementTarget = nullptr;
        }

        mem::RemoveHook(&g_insTarget);
        mem::RemoveHook(&g_commitTarget);
        mem::RemoveHook(&g_expandTarget); // after the restore above, which
                                          // still calls its trampoline
        mem::RemoveHook(&g_evalWantedTarget);
        mem::RemoveHook(&g_bountyServerTickTarget4014);
        oServerBountyTick4014 = nullptr;
        g_bountyServerClearBackoffUntil.store(0, std::memory_order_relaxed);
        g_bountyServerWasEnabled.store(false, std::memory_order_relaxed);
        mem::RemoveHook(&g_bountyRegisterTarget4014);
        oCanRegisterBounty4014 = nullptr; g_clearBounty4014 = nullptr;
        oItemInfoGetOrLoadRow = nullptr; g_gvTableGlobal = 0;
        g_bountyServerVtable4014 = g_bountyFactionGlobal4014 = g_bountyRegisterReturn4014 = 0;
        g_bountyAttempt4014 = {};
        // REMOVED (v1.4.5): g_registerCrimeTarget no longer exists
        g_holder.store(0);
        g_serverHolder.store(0);
        g_serverContainer.store(0);
        g_candCount.store(0);
        g_storages.clear();
    }

    bool Inventory::Ready()
    {
        return CurrentHolder() != 0;
    }

    static void RefreshImplCore(bool force)
    {
        const ULONGLONG now = GetTickCount64();
        if (!force && now - g_lastRefresh < 120) return; // ~8 Hz is plenty for a menu
        g_lastRefresh = now;

        g_storages.clear();

        const uintptr_t holder = CurrentHolder();
        if (!holder) return;

        uintptr_t buckets = 0;
        uint32_t  bcount  = 0;
        if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return;
        if (!Read32(holder + kOff_InvHolder_Count, &bcount)) return;
        if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return;

        // One bucket = one storage (see offsets.h).
        for (uint32_t b = 0; b < bcount; ++b)
        {
            uintptr_t bucket = 0;
            if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

            uint16_t stype = 0;
            if (!Read16(bucket + kOff_InvBucket_Type, &stype)) continue;

            uintptr_t slots = 0;
            uint16_t  scount = 0;
            if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
            if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

            Storage store{};
            store.type = stype;
            // Name: the game's own localised text first, then the engine key
            // made readable, then the bare type. Each fallback is one step less
            // informative but never wrong, and never blank. Where that name
            // turns out to be ambiguous (or never resolved), the pass after the
            // walk substitutes ours - it can only tell once every storage is in.
            if (!StorageKeyForType(stype, store.key, sizeof(store.key)))
                store.key[0] = 0;
            store.rank      = store.key[0] ? StorageRank(store.key) : kStorageStyleCount;
            store.gameNamed = StorageNameForType(stype, store.name, sizeof(store.name));
            if (!store.gameNamed)
            {
                if (store.key[0])
                    Prettify(store.key, store.name, sizeof(store.name));
                else
                    snprintf(store.name, sizeof(store.name), "Storage #%u", stype);
            }
            store.haveSlots = StorageSlotsForType(stype, &store.defSlots, &store.maxSlots);
            // Live bucket gauge: the game's own footer bakes the denominator at
            // load and never re-renders it while the screen is open, so the mod
            // carries the truth itself (bucket+0x12 used, +0x14 cap).
            Read16(bucket + kOff_InvBucket_UsedSlots, &store.usedSlots);
            Read16(bucket + kOff_InvBucket_MaxSlots, &store.bucketCap);

            for (uint16_t i = 0; i < scount; ++i)
            {
                const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                uint16_t tid = 0;
                int64_t  qty = 0;
                if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == kInvSlot_EmptyType || tid == 0) continue;
                if (!Read64(slot + kOff_InvSlot_Quantity, &qty) || qty <= 0) continue;

                Item it{};
                it.slot      = slot;
                it.typeId    = tid;
                it.qty       = qty;
                it.bucketIdx = b;
                it.slotIdx   = i;
                it.tier      = TierOfType(tid);

                // Name: the game's own localised text first, then the engine
                // key prettified, then a bare id. Each fallback is one step
                // less informative but never wrong.
                if (!DisplayNameForType(tid, it.name, sizeof(it.name)))
                {
                    if (KeyForType(tid, it.key, sizeof(it.key)))
                        Prettify(it.key, it.name, sizeof(it.name));
                    else
                        snprintf(it.name, sizeof(it.name), "Item #%u", tid);
                }
                if (!it.key[0] && !KeyForType(tid, it.key, sizeof(it.key)))
                    it.key[0] = 0;
                if (!IconForType(tid, it.icon, sizeof(it.icon)))
                    it.icon[0] = 0; // no icon is normal (contribution tokens, ...)

                if (!CategoryOfType(tid, &it.cat))
                    it.cat = kNoCategory; // category tree unreadable for this item

                const char* catName = GetItemCategoryLabel(it);
                Group* g = nullptr;
                for (auto& cand : store.groups)
                    if (SameGroup(cand, it, catName)) { g = &cand; break; }
                if (!g)
                {
                    Group ng{};
                    DescribeGroup(ng, it, catName);
                    store.groups.push_back(std::move(ng));
                    g = &store.groups.back();
                }
                g->items.push_back(it);
            }

            if (store.groups.empty()) continue; // storage holds nothing - don't list it

            for (auto& g : store.groups)
                std::sort(g.items.begin(), g.items.end(), [](const Item& a, const Item& b) {
                    return _stricmp(a.name, b.name) < 0;
                });

            // Tab order, straight out of category info / _orderIndex.
            std::sort(store.groups.begin(), store.groups.end(), GroupBefore);

            g_storages.push_back(std::move(store));
        }

        // Curated order (kStorageStyle), then by type so unlisted storages still
        // have a stable order among themselves rather than one inherited from
        // bucket layout.
        std::sort(g_storages.begin(), g_storages.end(), [](const Storage& a, const Storage& b) {
            if (a.rank != b.rank) return a.rank < b.rank;
            return a.type < b.type;
        });

        // Now settle the names the game could not. Several storages share one
        // localised name - it calls your pack, your quest items, your camp
        // currency and the warehouse's player-side pane all "Inventory", because
        // in its own screens the surrounding UI says which you are looking at.
        // Names are compared before ANY is rewritten, or renaming the first
        // would stop the rest from looking like duplicates.
        const size_t n = g_storages.size();
        std::vector<bool> ambiguous(n, false);
        for (size_t i = 0; i < n; ++i)
            for (size_t j = 0; j < n; ++j)
                if (i != j && strcmp(g_storages[i].name, g_storages[j].name) == 0)
                {
                    ambiguous[i] = true;
                    break;
                }
        for (size_t i = 0; i < n; ++i)
        {
            Storage& s = g_storages[i];
            if (!ambiguous[i] && s.gameNamed) continue; // the game's name is good - keep it
            if (!s.key[0]) continue;                    // nothing to go on; leave the fallback
            if (const char* ours = StorageStyleName(s.key))
            {
                snprintf(s.name, sizeof(s.name), "%s", ours);
                continue;
            }
            if (!ambiguous[i]) continue; // unnamed but unique: the key-derived name will do
            // An ambiguous storage we have no name for (a new one, or a patch
            // that renamed a key): qualify it rather than show a second row that
            // reads identically to another.
            char q[sizeof(s.name)];
            snprintf(q, sizeof(q), "%s (%s)", s.name, s.key);
            snprintf(s.name, sizeof(s.name), "%s", q);
        }
    }

    static void RefreshImpl(bool force)
    {
        if (!Player::Ready()) return;
        __try
        {
            RefreshImplCore(force);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            g_storages.clear();
        }
    }

    void Inventory::Refresh()      { RefreshImpl(false); }
    void Inventory::ForceRefresh() { RefreshImpl(true); }

    int Inventory::StorageCount() { return static_cast<int>(g_storages.size()); }

    const char* Inventory::StorageName(int st)
    {
        const Storage* s = StorageAt(st);
        return s ? s->name : "";
    }

    const char* Inventory::StorageKey(int st)
    {
        const Storage* s = StorageAt(st);
        return s ? s->key : "";
    }

    bool Inventory::StorageSlots(int st, int* defaultSlots, int* maxSlots)
    {
        const Storage* s = StorageAt(st);
        if (!s || !s->haveSlots) return false;
        if (defaultSlots) *defaultSlots = s->defSlots;
        if (maxSlots)     *maxSlots     = s->bucketCap; // LIVE bucket cap, not the table
        return true;
    }

    int Inventory::StorageItemCount(int st)
    {
        const Storage* s = StorageAt(st);
        if (!s) return 0;
        int n = 0;
        for (const auto& g : s->groups) n += static_cast<int>(g.items.size());
        return n;
    }

    int Inventory::StorageUsedSlots(int st)
    {
        const Storage* s = StorageAt(st);
        return s ? static_cast<int>(s->usedSlots) : 0;
    }

    int Inventory::CategoryCount(int st)
    {
        const Storage* s = StorageAt(st);
        return s ? static_cast<int>(s->groups.size()) : 0;
    }

    const char* Inventory::CategoryName(int st, int cat)
    {
        const Group* g = GroupAt(st, cat);
        return g ? g->label : "";
    }

    int Inventory::ItemCount(int st, int cat)
    {
        const Group* g = GroupAt(st, cat);
        return g ? static_cast<int>(g->items.size()) : 0;
    }

    bool Inventory::GetItem(int st, int cat, int idx, const char** name, int64_t* qty,
                            const char** icon)
    {
        const Item* it = ItemAt(st, cat, idx);
        if (!it) return false;
        if (name) *name = it->name;
        if (qty)  *qty  = it->qty;
        if (icon) *icon = it->icon;
        return true;
    }

    bool Inventory::GetItemInfo(int st, int cat, int idx, ItemInfo* out)
    {
        if (!out) return false;
        const Item* it = ItemAt(st, cat, idx);
        if (!it) return false;
        out->name   = it->name;
        out->key    = it->key;
        out->icon   = it->icon;
        out->qty    = it->qty;
        out->typeId = it->typeId;
        out->tier   = it->tier;
        return true;
    }

    const char* Inventory::CategoryTab(int st, int cat)
    {
        const Group* g = GroupAt(st, cat);
        return g ? g->tab : "";
    }

    const char* Inventory::CategoryIcon(int st, int cat)
    {
        const Group* g = GroupAt(st, cat);
        return g ? g->icon : "";
    }

    bool Inventory::SetAllMaxStackSizes(bool enable, int64_t value)
    {
        if (!InventoryWritesAllowed()) return false;
        if (!g_itemTableGlobal) return false;
        uintptr_t table = 0;
        if (!ReadPtr(g_itemTableGlobal, &table)) return false;
        InfoTableView view{};
        if (!ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014) || view.count == 0 || view.count > 65536) return false;
        const uint32_t count = view.count;

        const uintptr_t stackOff = kOff_ItemDef_MaxStackCount;    // 0x18 (i64)
        const uintptr_t capOff = ItemCapOffset();

        if (g_stackCaptured.size() != count)
        {
            g_origMaxStack.assign(count, 0);
            g_origApplyCap.assign(count, 0);
            g_stackCaptured.assign(count, false);
        }
        if (value < 1) value = 1;

        bool any = false;
        for (uint32_t row = 0; row < count; ++row)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, static_cast<uint16_t>(row), &def)) continue;

            if (!g_stackCaptured[row])
            {
                int64_t origVal = 0;
                uint8_t origCap = 0;
                Read64(def + stackOff, &origVal);
                Read8(def + capOff, &origCap);
                g_origMaxStack[row]  = origVal;
                g_origApplyCap[row]  = origCap;
                g_stackCaptured[row] = true;
            }

            // Only scale genuinely stackable items (materials, consumables, arrows, pouches, currency).
            // NEVER alter non-stackable items (Weapons, Shields, Armor, Accessories, Quest Flyers/Docs)
            // because forcing applyMaxStackCap=1 on unique items breaks engine item creation and
            // triggers server validation Error 298648703 when receiving quest rewards.
            const bool isStackable = (g_origMaxStack[row] > 1) || (g_origApplyCap[row] == 1);
            if (!isStackable) continue;

            if (enable)
            {
                Write64(def + stackOff, static_cast<uint64_t>(value));
                // Currency (Money_Copper) retains applyMaxStackCap=0 so shop purchases work flawlessly,
                // while scaling maxStackCount to value (999,999,999) to keep everything in 1 single slot!
                char k[64]{};
                if (KeyForType(static_cast<uint16_t>(row), k, sizeof(k)) &&
                    (_stricmp(k, "Money_Copper") == 0 || _stricmp(k, "Money_Camp_Money") == 0 || _stricmp(k, "Money_Exchange") == 0))
                {
                    Write8(def + capOff, 0);
                }
                else
                {
                    Write8(def + capOff, 1);
                }
                any = true;
            }
            else if (g_stackCaptured[row])
            {
                Write64(def + stackOff, static_cast<uint64_t>(g_origMaxStack[row]));
                Write8(def + capOff, g_origApplyCap[row]);
                any = true;
            }
        }

        // Automatically consolidate and merge all duplicate stacks (including Money) into 1 master slot
        if (enable && any)
        {
            ConsolidateAllItems();
        }

        return any;
    }

    bool IsTypeStackable(uint16_t typeId)
    {
        if (typeId < g_origMaxStack.size() && g_stackCaptured[typeId])
            return (g_origMaxStack[typeId] > 1) || (g_origApplyCap[typeId] == 1);

        uintptr_t def = 0;
        if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false;
        int64_t maxS = 0;
        uint8_t cap = 0;
        Read64(def + kOff_ItemDef_MaxStackCount, &maxS);
        Read8(def + ItemCapOffset(), &cap);
        return (maxS > 1) || (cap == 1);
    }

    namespace
    {
        bool g_noCooldownApplied = false;
        std::vector<std::vector<uint16_t>> g_origCooltimes;
        std::vector<int64_t> g_origRespawnTimes;
        bool g_cooltimesCaptured = false;

        bool g_charCooltimesCaptured = false;
        std::vector<int64_t> g_origCharCooltimes;

        bool SetAllCharacterCooldowns(bool enable)
        {
            // TU 2.04: _callMercenaryCoolTime at +0x158. The table is found by row data
            // (ResolveCharacterTable), never by this name, which no resolver references.
            const bool tu204 = core::GetGameVersion().revision >= 3400;
            const uintptr_t coolOff = tu204 ? 0x158 : 0x70;
            if (!g_characterTableGlobal && (!tu204 || ModernInfo()))
                g_characterTableGlobal = FindTableGlobal("characterinfo");
            if (!g_characterTableGlobal) return false;
            uintptr_t table = 0;
            if (!ReadPtr(g_characterTableGlobal, &table)) return false;
            InfoTableView view{};
            if (!ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014) || view.count == 0 || view.count > 65536) return false;
            const uint32_t count = view.count;

            if (!g_charCooltimesCaptured || g_origCharCooltimes.size() != count)
            {
                g_origCharCooltimes.assign(count, 0);
                for (uint32_t row = 0; row < count; ++row)
                {
                    uintptr_t def = 0;
                    if (!DefForRow(g_characterTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                    int64_t ct = 0;
                    Read64(def + coolOff, &ct);
                    g_origCharCooltimes[row] = ct;
                }
                g_charCooltimesCaptured = true;
            }

            bool any = false;
            for (uint32_t row = 0; row < count; ++row)
            {
                uintptr_t def = 0;
                if (!DefForRow(g_characterTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                const int64_t targetCt = enable ? 0 : g_origCharCooltimes[row];
                if (Write64(def + coolOff, targetCt))
                    any = true;
            }
            return any;
        }

        // TU 2.04 ItemInfo: _cooltime is a per-row object of three i64 at def+0x1D8;
        // _respawnTimeSeconds is i64 at def+0x220 (-1 = never, left alone).
        bool SetAllItemCooldowns204(bool enable)
        {
            struct Saved { int64_t cool[3]; int64_t respawn; };
            static std::vector<Saved> s_saved;
            uintptr_t table = 0;
            InfoTableView view{};
            if (!g_itemTableGlobal || !ReadPtr(g_itemTableGlobal, &table) ||
                !ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014) || view.count == 0 || view.count > 65536)
                return false;
            const uint32_t count = view.count;
            const uintptr_t cooldownOffset = ModernInfo() ? kOff_ItemDef_Cooltime_TU207 : 0x1D8;
            const uintptr_t respawnOffset = ModernInfo() ? kOff_ItemDef_RespawnTimeSeconds_TU207 : 0x220;
            if (s_saved.size() != count)
            {
                if (!enable) return false;
                s_saved.assign(count, Saved{});
                for (uint32_t row = 0; row < count; ++row)
                {
                    uintptr_t def = 0, cool = 0;
                    if (!DefForRow(g_itemTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                    Read64(def + respawnOffset, &s_saved[row].respawn);
                    if (ReadPtr(def + cooldownOffset, &cool) && cool >= kMinPointer)
                        for (int k = 0; k < 3; ++k)
                            Read64(cool + k * 8, &s_saved[row].cool[k]);
                }
            }
            bool any = false;
            for (uint32_t row = 0; row < count; ++row)
            {
                uintptr_t def = 0, cool = 0;
                if (!DefForRow(g_itemTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                const Saved& saved = s_saved[row];
                if (ReadPtr(def + cooldownOffset, &cool) && cool >= kMinPointer)
                    for (int k = 0; k < 3; ++k)
                        if (saved.cool[k] > 0 && Write64(cool + k * 8, enable ? 0 : saved.cool[k]))
                            any = true;
                if (saved.respawn > 0)
                    Write64(def + respawnOffset, enable ? 0 : saved.respawn);
            }
            return any;
        }

        bool SetAllItemCooldowns(bool enable)
        {
            SetAllCharacterCooldowns(enable);
            if (core::GetGameVersion().revision >= 3400) return SetAllItemCooldowns204(enable);

            if (!g_itemTableGlobal) return false;
            uintptr_t table = 0;
            if (!ReadPtr(g_itemTableGlobal, &table)) return false;
            InfoTableView view{};
            if (!ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014) || view.count == 0 || view.count > 65536) return false;
            const uint32_t count = view.count;

            if (!g_cooltimesCaptured || g_origCooltimes.size() != count)
            {
                g_origCooltimes.resize(count);
                g_origRespawnTimes.assign(count, 0);
                for (uint32_t row = 0; row < count; ++row)
                {
                    uintptr_t def = 0;
                    if (!DefForRow(g_itemTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                    g_origCooltimes[row].resize(10);
                    for (int k = 0; k < 10; ++k)
                    {
                        uint16_t ct = 0;
                        Read16(def + 0x20C + k * 2, &ct);
                        g_origCooltimes[row][k] = ct;
                    }
                    int64_t respawn = 0;
                    Read64(def + 0x3F0, &respawn);
                    g_origRespawnTimes[row] = respawn;
                }
                g_cooltimesCaptured = true;
            }

            bool any = false;
            for (uint32_t row = 0; row < count; ++row)
            {
                uintptr_t def = 0;
                if (!DefForRow(g_itemTableGlobal, static_cast<uint16_t>(row), &def)) continue;

                for (int k = 0; k < 10; ++k)
                {
                    const uint16_t targetCt = enable ? 0 : g_origCooltimes[row][k];
                    if (Write16(def + 0x20C + k * 2, targetCt))
                        any = true;
                }
                const int64_t targetRespawn = enable ? 0 : g_origRespawnTimes[row];
                Write64(def + 0x3F0, targetRespawn);
            }
            return any;
        }
    }

    namespace
    {
        // Apply (enable=true) or restore (enable=false) the slot cap on every
        // bucket of one holder, by driving the game's OWN expansion setter
        // (kSig_InvSetExpandSlots) rather than writing the cap field. The cap
        // is a derived cache of the expansion count, so poking it is undone by
        // the next expansion sync or slot-expansion buff; the setter maintains
        // every dependent field together. See offsets.h.
        //
        // Shared by both the client and server-authority holders, same
        // dual-write reasoning as the quantity editor: driving only one side
        // risks the per-frame reconcile fighting it back (unconfirmed for this
        // field specifically - needs live verification - but matching the
        // established pattern is the safe default).
        //
        // IDEMPOTENT, and called every tick rather than on change: loading a
        // save frees every bucket and constructs new ones at vanilla caps, so
        // an apply that only ran when the toggle changed silently stopped
        // working after the first load (LIVE-CONFIRMED 2026-07-15: worked on
        // first load, dead on every reload). The same rebuild-from-underneath
        // happens whenever a slot-expansion buff recomputes the cap. So rather
        // than trying to detect a rebuild, every bucket whose cap already
        // matches the target is skipped and the rest are re-driven - which
        // self-heals both cases for one u16 read per bucket per frame.
        //
        // Must run on the game thread (Tick() does).
        // NOTE: We do NOT mutate the InventoryInfo table (_defaultSlotCount /
        // _maxSlotCount). The slot-size feature works purely by driving the
        // engine's OWN expansion setter (kSig_InvSetExpandSlots). Mutating the
        // table was what made OverrideExpandForType compute expand=0 (defSlots
        // was already set to targetSlots, so targetSlots-defSlots==0), which
        // locked every row past row 2 behind padlocks and caused the server
        // Free-Space Gate to reject all vendor purchases. See XeTrinityz-reference.
        bool ApplySlotCapToHolderInRealm(uintptr_t holder, bool enable, uint16_t value, const NativeAddPair* pair = nullptr)
        {
            if (!HolderLooksValid(holder)) return false;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return false;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return false;

            bool any = false;
            for (uint32_t b = 0; b < bcount; ++b)
            {
                if (pair && !NativeAddPairCurrent(*pair)) return false;
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

                // The setter is keyed by storage type, not by bucket address.
                // 0xFFFF is the constructors' "unset" marker - never a storage.
                uint16_t type = 0;
                if (!Read16(bucket + kOff_InvBucket_Type, &type) || type == kInvSlot_EmptyType) continue;

                uint16_t expand = 0;
                uint16_t defSlots = 0;
                if (enable)
                {
                    // `value` is a target CAP but the setter takes an EXPANSION,
                    // and the resulting cap is _defaultSlotCount + expansion.
                    // Each storage has its own default, so convert per bucket.
                    if (!OverrideExpandForType(type, value, &expand, &defSlots))
                    {
                        // No InventoryInfo row for this bucket type (e.g. Materials,
                        // Provisions, or other category-specific buckets). Compute
                        // defSlots directly from the bucket's CURRENT live state:
                        //   defSlots = cap - currentExpand
                        // In vanilla: currentExpand = 0 so defSlots = cap (correct).
                        // After our first apply: currentExpand = value - defSlots,
                        // so this stays self-consistent across ticks.
                        uint16_t curCap = 0, curExpand = 0;
                        if (!Read16(bucket + kOff_InvBucket_MaxSlots, &curCap)) continue;
                        Read16(bucket + kOff_InvBucket_ExpandSlots, &curExpand);
                        defSlots = (curCap >= curExpand) ? static_cast<uint16_t>(curCap - curExpand) : 0;
                        uint16_t targetCap = static_cast<uint16_t>(value);
                        if (targetCap > 1460) targetCap = 1460;
                        expand   = (static_cast<int>(targetCap) > defSlots)
                                   ? static_cast<uint16_t>(targetCap - defSlots) : 0;
                    }

                    // Never shrink a bucket below its currently occupied slots.
                    uint16_t usedNow = 0;
                    if (Read16(bucket + kOff_InvBucket_UsedSlots, &usedNow) && usedNow <= 1460 &&
                        static_cast<uint32_t>(defSlots) + expand < usedNow)
                    {
                        expand = (usedNow > defSlots) ? static_cast<uint16_t>(usedNow - defSlots) : 0;
                    }

                    // Capture BEFORE the skip test so restore always knows the
                    // bucket's true vanilla expansion even if it matched early.
                    CaptureOrigExpandOnce(bucket, type);

                    // Skip only when BOTH the live cap AND expansion count match;
                    // still ensure the backing slot vector is grown >= cap.
                    const uint16_t wantCap = static_cast<uint16_t>(defSlots + expand);
                    uint16_t cap = 0, curExp = 0;
                    if (Read16(bucket + kOff_InvBucket_MaxSlots, &cap) &&
                        Read16(bucket + kOff_InvBucket_ExpandSlots, &curExp) &&
                        cap == wantCap && curExp == expand)
                    {
                        if (pair && !NativeAddPairCurrent(*pair)) return false;
                        GrowSlotArray(bucket, cap);
                        any = true;
                        continue;
                    }
                }
                else if (!FindOrigBucketCap(bucket, type, &expand))
                {
                    continue; // never touched this bucket - leave it alone
                }
                else
                {
                    // Restore drives the engine setter with the captured vanilla
                    // expansion. Because _defaultSlotCount is never clobbered,
                    // StorageSlotsForType directly returns vanilla defSlots.
                    uint16_t maxS = 0;
                    if (!StorageSlotsForType(type, &defSlots, &maxS))
                    {
                        // No table row or row evicted: recover vanilla defSlots
                        // by subtracting the bucket's CURRENT (modded) expand,
                        // NOT the target origExpand.
                        uint16_t curCap = 0, curExpand = 0;
                        Read16(bucket + kOff_InvBucket_MaxSlots, &curCap);
                        Read16(bucket + kOff_InvBucket_ExpandSlots, &curExpand);
                        defSlots = (curCap >= curExpand) ? static_cast<uint16_t>(curCap - curExpand) : 0;
                    }
                }

                int err = 0;
                if (pair && !NativeAddPairCurrent(*pair)) return false;
                if (oSetExpandSlots20202)
                    oSetExpandSlots20202(reinterpret_cast<void*>(holder), &err, type, expand);
                else if (oSetExpandSlots)
                    oSetExpandSlots(reinterpret_cast<void*>(holder), &err, nullptr, type, expand);
                if (ModernInfo() && err != 0) continue;
                if (pair && !NativeAddPairCurrent(*pair)) return false;

                // Guarantee maxSlots and expandSlots are updated on ALL buckets
                // (including Food/Provisions, Materials, Crafting which have no InventoryInfo row)
                Write16(bucket + kOff_InvBucket_ExpandSlots, expand);
                Write16(bucket + kOff_InvBucket_DeltaRaw, expand);
                Write16(bucket + kOff_InvBucket_DeltaClamped, expand);
                const uint16_t finalCap = static_cast<uint16_t>(defSlots + expand);
                Write16(bucket + kOff_InvBucket_MaxSlots, finalCap);
                if (enable) GrowSlotArray(bucket, finalCap); // keep the array >= cap
                any = true;
                if (type == 1)
                    LOG("inventory: slot cap type1 -> cap=%u (engineSetter=%d err=%d holder=%p)",
                        static_cast<unsigned>(defSlots + expand),
                        oSetExpandSlots20202 || oSetExpandSlots ? 1 : 0, err,
                        reinterpret_cast<void*>(holder));
            }
            return any;
        }

        bool ApplySlotCapToHolder(uintptr_t holder, bool enable, uint16_t value)
        {
            if (!InventoryWritesAllowed()) return false;
            const uintptr_t client = CurrentHolder(), server = ServerHolder();
            if (!holder || (holder != client && holder != server)) return false;
            Inventory::RealmState previous{};
            if (!Inventory::SwitchRealm(holder == server && holder != client ? 1 : 0, previous)) return false;
            bool applied = false, restored = false;
            __try { applied = ApplySlotCapToHolderInRealm(holder, enable, value); }
            __finally { restored = Inventory::RestoreRealm(previous); }
            return applied && restored;
        }

        bool ApplyNativePairSlotCap(const NativeAddPair& pair, bool server, bool enable, uint16_t value)
        {
            if (!InventoryWritesAllowed() || !NativeAddPairCurrent(pair)) return false;
            Inventory::RealmState previous{};
            if (!Inventory::SwitchRealm(server ? 1 : 0, previous)) return false;
            bool applied = false, restored = false;
            __try
            {
                if (NativeAddPairCurrent(pair))
                    applied = ApplySlotCapToHolderInRealm(server ? pair.server.holder : pair.client.holder, enable, value, &pair);
            }
            __finally { restored = Inventory::RestoreRealm(previous); }
            return applied && restored;
        }

        bool SetAllTableMaxSlots(bool enable, uint16_t value)
        {
            if (!g_invTableGlobal) EnsureTablesResolved();
            if (!g_invTableGlobal) return false;
            uintptr_t table = 0;
            if (!ReadPtr(g_invTableGlobal, &table) || table < kMinPointer) return false;
            InfoTableView view{};
            if (!ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014) || view.count == 0 || view.count > 4096) return false;
            const uint32_t count = view.count;

            static std::vector<uint16_t> s_origTableMax;
            static std::vector<uint8_t>  s_origTableCaptured;

            if (s_origTableMax.size() != count)
            {
                s_origTableMax.assign(count, 0);
                s_origTableCaptured.assign(count, 0);
            }

            // PE 1.0.0.4090 engine hard cap g_MaxInventorySlots (0x1470390A8) = 1460.
            // Only raise _maxSlotCount (+0x12) so VaryExpand never rejects with
            // Error 298648703, and NEVER clobber _defaultSlotCount (+0x0E):
            //  - Keeping _defaultSlotCount vanilla lets OverrideExpandForType
            //    compute exact non-zero expansion counts (e.g. target=120 -> expand=70
            //    on a 50-slot pack, instead of forcing 240).
            //  - TU 2.07 InventoryInfo rows TTL-evict after 30s (0x1405c94fe) and
            //    reload vanilla _defaultSlotCount from disk; keeping bucket[+0x1A]
            //    as the real expansion keeps bucket[+0x14] = origDef + expand
            //    rock-solid across TTL reloads and realtime UI refreshes.
            const uint16_t targetM = enable ? ((value > 1460) ? 1460 : value) : 0;
            bool any = false;
            static ULONGLONG s_lastTableLog = 0;
            const ULONGLONG nowT = GetTickCount64();
            const bool logTable = enable && (nowT - s_lastTableLog > 30000);
            if (logTable) s_lastTableLog = nowT;
            int rowsWritten = 0;
            for (uint32_t row = 0; row < count; ++row)
            {
                uintptr_t def = 0;
                if (!DefForRow(g_invTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                uint16_t curM = 0;
                if (!Read16(def + InventoryMaxOffset(), &curM)) continue;
                // Capture lazily per row so rows evicted during an earlier pass
                // are recorded with their genuine vanilla max once loaded.
                if (!s_origTableCaptured[row])
                {
                    s_origTableMax[row] = curM;
                    s_origTableCaptured[row] = 1;
                }
                const uint16_t finalM = enable
                    ? ((targetM > s_origTableMax[row]) ? targetM : s_origTableMax[row])
                    : s_origTableMax[row];
                if (curM == finalM)
                    continue;
                if (Write16(def + InventoryMaxOffset(), finalM))
                {
                    any = true;
                    ++rowsWritten;
                }
            }
            if (logTable && rowsWritten > 0)
                LOG("inventory: slot table: %d/%u row(s) maxSlotCount raised to >=%u.",
                    rowsWritten, static_cast<unsigned>(count),
                    static_cast<unsigned>(targetM));
            return any;
        }
    }

    bool Inventory::SetAllSlotSizes(bool enable, int value)
    {
        if (!InventoryWritesAllowed()) return false;
        if (value < 1) value = 1;
        if (value > 1460) value = 1460;
        const uint16_t v = static_cast<uint16_t>(value);

        bool any = false;
        if (SetAllTableMaxSlots(enable, v)) any = true;
        if (ModernInfo())
        {
            NativeAddPair pair{};
            if (ResolveNativeAddPair(pair))
            {
                if (ApplyNativePairSlotCap(pair, true, enable, v)) any = true;
                if (ApplyNativePairSlotCap(pair, false, enable, v)) any = true;
            }
            else
            {
                // Fallback if client-registry pair is temporarily unresolved:
                // still update live client/server holders in real time instead
                // of deferring until a save reload.
                if (ApplySlotCapToHolder(CurrentHolder(), enable, v)) any = true;
                if (ApplySlotCapToHolder(ServerHolder(), enable, v)) any = true;
            }
            // InvSetExpandSlots lazy-loads any TTL-evicted InventoryInfo rows;
            // re-stamp _maxSlotCount so freshly loaded rows allow up to v.
            if (enable && SetAllTableMaxSlots(true, v)) any = true;
        }
        else
        {
            if (ApplySlotCapToHolder(CurrentHolder(), enable, v)) any = true;
            if (ApplySlotCapToHolder(ServerHolder(), enable, v)) any = true;
        }

        // Restores are one-shot: once every live bucket has been put back,
        // the captures have served their purpose, and holding them would only
        // let a recycled address hand a stale expansion to a later load.
        if (!enable && any && g_capLockInit)
        {
            EnterCriticalSection(&g_capLock);
            g_origBucketCap.clear();
            LeaveCriticalSection(&g_capLock);
        }
        return any;
    }

    // TABLE half only - plain u16 writes into the InventoryInfo rows, safe from
    // any thread (the menu calls it from the render thread). Raises _maxSlotCount
    // immediately so the next save load or game-thread bucket apply passes VaryExpand.
    void Inventory::StampSlotTableForLoad(int value)
    {
        if (!InventoryWritesAllowed()) return;
        if (value < 1) value = 1;
        if (value > 1460) value = 1460;
        __try { SetAllTableMaxSlots(true, static_cast<uint16_t>(value)); }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    // Raises the request Inventory::Tick consumes on the game thread. The
    // bucket pass may reallocate an engine slot array, which must never run
    // on the render thread.
    void Inventory::RequestSlotApply()
    {
        if (!InventoryWritesAllowed()) return;
        g_slotDirty.store(true, std::memory_order_release);
    }

    namespace
    {
        bool VerifyItemInfoLazyLoader(uintptr_t fn)
        {
            if (!fn || !info_keys_detail::Executable(fn)) return false;
            // Exact verified PE 4014 prologue for ItemInfoTable::GetOrLoadRow (0x1403F0F50):
            //   mov [rsp+8],rbx; mov [rsp+18],rbp; mov [rsp+20],rsi; push rdi; sub rsp,30;
            //   mov ebp,edx; mov rsi,rcx; cmp edx,[rcx+20]
            static constexpr uint8_t kPrologue[28] = {
                0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x18,
                0x48, 0x89, 0x74, 0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x30,
                0x8B, 0xEA, 0x48, 0x8B, 0xF1, 0x3B, 0x51, 0x20
            };
            uint8_t bytes[sizeof(kPrologue)]{};
            return mem::ReadBytes(fn, bytes, sizeof(bytes)) &&
                   std::memcmp(bytes, kPrologue, sizeof(kPrologue)) == 0;
        }

        void ResolveItemInfoLazyLoader()
        {
            if (oItemInfoGetOrLoadRow || !ModernInfo()) return;
            uintptr_t candidate = 0;
            if (oBucketTypeForItem)
            {
                const uintptr_t base = reinterpret_cast<uintptr_t>(oBucketTypeForItem);
                uint8_t ins[10]{};
                // oBucketTypeForItem + 0x26: mov rcx, [rip+itemTable]; mov edx, ebx; call GetOrLoadRow
                if (mem::ReadBytes(base + 0x26, ins, sizeof(ins)) &&
                    ins[0] == 0x48 && ins[1] == 0x8B && ins[2] == 0x0D &&
                    ins[7] == 0x8B && ins[8] == 0xD3 && ins[9] == 0xE8)
                {
                    candidate = mem::ResolveCall(base + 0x2F);
                }
            }
            if (!VerifyItemInfoLazyLoader(candidate))
            {
                candidate = 0;
                if (mem::CountMatches(kSig_ItemInfoGlobal_TU207, 2) == 1)
                {
                    const uintptr_t site = mem::FindPattern(kSig_ItemInfoGlobal_TU207);
                    if (site) candidate = mem::ResolveCall(site + 20);
                }
            }
            if (VerifyItemInfoLazyLoader(candidate))
            {
                oItemInfoGetOrLoadRow = reinterpret_cast<ItemInfoGetOrLoadRow_t>(candidate);
                LOG_OK("inventory: TU2.07 ItemInfo lazy-row loader resolved @ %p.", reinterpret_cast<void*>(candidate));
            }
        }

        bool ValidModernItemRow(uint16_t typeId)
        {
            if (!ModernInfo() || !oItemInfoGetOrLoadRow || !g_itemTableGlobal ||
                !typeId || typeId == kInvSlot_EmptyType)
                return false;
            uintptr_t table = 0;
            InfoTableView view{};
            return ReadPtr(g_itemTableGlobal, &table) && table >= kMinPointer &&
                   ReadInfoTable(table, view, true) && typeId < view.count;
        }

        // Game-thread only: materializes lazy-unloaded ItemInfo rows for the
        // upcoming queued single/bulk adds right before RunPendingAdd/CommitAdd
        // runs. Defined below alongside the add queues.
        void MaterializeQueuedItemDefs();

        void RunPendingAdd(); // defined below, with the add-item path

        struct TrackedItemState
        {
            uint16_t typeId = 0;
            int64_t  qty = 0;
            char     name[64]{};
            char     key[64]{};
            char     icon[96]{};
        };
        void TrackInventoryChanges()
        {
            static InventoryScan scan{};
            static std::map<uint16_t, int64_t> previous, current;
            static uintptr_t previousHolder = 0, previousWorld = 0;
            static bool initialized = false;
            static bool comparing = false;
            static std::map<uint16_t, int64_t>::const_iterator compareAt;
            static ULONGLONG nextLap = 0;
            if (!Player::Ready()) { scan = {}; current.clear(); initialized = comparing = false; return; }
            if (Inventory::IsTransactionActive()) return;
            const ULONGLONG now = GetTickCount64();
            if (now < nextLap) return;
            const uintptr_t holder = CurrentHolder();
            const uintptr_t world = Player::GetControlledOwner();
            const uint64_t mutation = g_inventoryMutation.load(std::memory_order_acquire);
            if (holder != previousHolder || world != previousWorld)
            {
                previousHolder = holder; previousWorld = world;
                initialized = comparing = false; previous.clear(); current.clear(); scan = {};
            }
            if (!comparing)
            {
                if (!scan.Bind(holder, SlotStride(), mutation)) { scan = {}; current.clear(); return; }
                const auto result = scan.Slice([&](uintptr_t slot) {
                    uint16_t tid = 0;
                    int64_t qty = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid)) return false;
                    if (!tid || tid == kInvSlot_EmptyType) return true;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &qty)) return false;
                    if (qty > 0)
                    {
                        auto& total = current[tid];
                        if (qty > INT64_MAX - total) return false;
                        total += qty;
                    }
                    return true;
                }, [](const InventoryScan&) { return true; });
                if (result == InventoryScan::Result::Invalid || Inventory::IsTransactionActive() ||
                    !scan.Bind(CurrentHolder(), SlotStride(), g_inventoryMutation.load(std::memory_order_acquire)))
                {
                    scan = {}; current.clear(); return;
                }
                if (result != InventoryScan::Result::Complete) return;
                compareAt = previous.cbegin();
                comparing = true;
            }
            // Resolve names only for actual losses, never every item each lap.
            // Bound final comparison too; one history-file update per visit.
            unsigned compared = 0;
            if (initialized) while (compareAt != previous.cend() && compared++ < 32)
            {
                const auto old = *compareAt++;
                const auto it = current.find(old.first);
                const int64_t qty = it == current.end() ? 0 : it->second;
                if (qty < old.second && !Equipment::IsItemEquippedOnAnyCharacter(old.first))
                {
                    TrackedItemState info{};
                    DisplayNameForType(old.first, info.name, sizeof(info.name));
                    KeyForType(old.first, info.key, sizeof(info.key));
                    IconForType(old.first, info.icon, sizeof(info.icon));
                    Inventory::RecordLostItem(old.first, old.second - qty, info.name, info.key, info.icon, "Sold / Discarded");
                    break;
                }
            }
            if (initialized && compareAt != previous.cend()) return;
            previous.swap(current); current.clear(); initialized = true;
            comparing = false; scan = {}; nextLap = now + 3000;
        }

        void RepairInventorySlice()
        {
            static InventoryScan scan{};
            static uint16_t occupied = 0;
            static bool server = false;
            static ULONGLONG nextLap = 0;
            const ULONGLONG now = GetTickCount64();
            if (now < nextLap || Inventory::IsTransactionActive()) return;
            const uintptr_t holder = server ? ServerHolder() : CurrentHolder();
            const uint64_t mutation = g_inventoryMutation.load(std::memory_order_acquire);
            if (!scan.Bind(holder, SlotStride(), mutation))
            {
                scan = {}; occupied = 0;
                if (!holder) { server = !server; nextLap = now + 1000; }
                return;
            }
            const auto result = scan.Slice([&](uintptr_t slot) {
                uint16_t tid = 0; int64_t qty = 0;
                if (!Read16(slot + kOff_InvSlot_TypeId, &tid)) return false;
                if (!tid || tid == kInvSlot_EmptyType) return true;
                if (!Read64(slot + kOff_InvSlot_Quantity, &qty)) return false;
                if (qty > 0) ++occupied;
                return true;
            }, [&](const InventoryScan& finished) {
                uint16_t used = 0;
                if (Inventory::IsTransactionActive() || mutation != g_inventoryMutation.load(std::memory_order_acquire) ||
                    !scan.Bind(server ? ServerHolder() : CurrentHolder(), SlotStride(), g_inventoryMutation.load(std::memory_order_acquire)) ||
                    !finished.BucketCurrent() ||
                    !Read16(finished.bucket + kOff_InvBucket_UsedSlots, &used)) return false;
                if (occupied < used) Write16(finished.bucket + kOff_InvBucket_UsedSlots, occupied);
                occupied = 0;
                return true;
            });
            if (result != InventoryScan::Result::Pending)
            {
                scan = {}; occupied = 0;
                if (result == InventoryScan::Result::Complete) { server = !server; nextLap = now + 1000; }
            }
        }
    }

    static void InventoryTickTracker()
    {
        __try
        {
            // Real-time tracker for items sold, discarded, or removed
            if (Player::Ready())
            {
                static ULONGLONG s_lastTrack = 0;
                const ULONGLONG now = GetTickCount64();
                if (now - s_lastTrack >= 50)
                {
                    s_lastTrack = now;
                    TrackInventoryChanges();
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    static void InventoryTickRepair()
    {
        __try
        {
            // Heal accounting in bounded slices; only lower used counts after a
            // complete bucket and unchanged holder/transaction epoch.
            if (Player::Ready())
            {
                static ULONGLONG s_lastRepair = 0;
                const ULONGLONG now = GetTickCount64();
                if (now - s_lastRepair >= 50)
                {
                    s_lastRepair = now;
                    RepairInventorySlice();
                    // Keep Money_Copper's max stack count raised and cap flag neutral so money never splits or drops (TU <= 1.18 only)
                    if (core::GetGameVersion().revision < 2625)
                    {
                        static ULONGLONG lastLegacyMoney = 0;
                        if (now - lastLegacyMoney >= 2000)
                        {
                            lastLegacyMoney = now;
                            const uint16_t moneyTid = Inventory::FindTypeIdByKey("Money_Copper");
                            uintptr_t moneyDef = 0;
                            if (moneyTid != 0 && DefForRow(g_itemTableGlobal, moneyTid, &moneyDef))
                            {
                                Write64(moneyDef + kOff_ItemDef_MaxStackCount, 999999999999ULL);
                                Write8(moneyDef + kOff_ItemDef_ApplyMaxStackCap, 0);
                            }
                        }
                    }
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    // Defined in the scan section below: warms the parallel-copy cache.
    void PrimePackCopiesFromTick();

    static void InventoryTickStackSlots()
    {
        __try
        {
            const State& st = State::Get();
            if (st.invStackSize && Player::Ready())
            {
                if (!g_stackApplied || g_stackAppliedVal != st.invStackSizeVal)
                {
                    if (Inventory::SetAllMaxStackSizes(true, st.invStackSizeVal))
                    {
                        g_stackApplied    = true;
                        g_stackAppliedVal = st.invStackSizeVal;
                    }
                }
            }
            else if (g_stackApplied)
            {
                if (Inventory::SetAllMaxStackSizes(false, 0))
                    g_stackApplied = false;
            }

            // Keep the parallel-pack-copy cache warm so add-item never scans
            // on the game thread (frame drop fix).
            if (Player::Ready())
            {
                static ULONGLONG s_lastCopyPrime = 0;
                const ULONGLONG nowC = GetTickCount64();
                if (nowC - s_lastCopyPrime > 2000)
                {
                    s_lastCopyPrime = nowC;
                    PrimePackCopiesFromTick();
                }
            }

            // Slot caps live on bucket objects that a save load destroys and rebuilds.
            // SetAllSlotSizes skips buckets that already match, so re-driving it costs a u16 read per bucket.
            // The TABLE half runs even before a world exists (main menu): the
            // game's inventory UI builds its per-load snapshot of
            // _defaultSlotCount during the load, so a toggle first flipped in
            // the menu - or any load AFTER the toggle - must find the table
            // already stamped, or the UI renders the vanilla denominator until
            // the next save reload (live: toggle at 06:34, load 07:00, UI still
            // 50; reload 07:02, UI 700 - table was 700 the whole time).
            // Consume a UI toggle or value-change request immediately on the game thread,
            // and keep buckets & TTL-reloaded InventoryInfo rows synced without needing a save reload.
            static ULONGLONG s_lastSlotTick = 0;
            const bool slotDirty = g_slotDirty.exchange(false, std::memory_order_acq_rel);
            const bool slotStateChanged = st.invSlotSize && (!g_slotApplied || g_slotAppliedVal != st.invSlotSizeVal);
            if ((slotDirty || slotStateChanged) && !g_commitActive.load(std::memory_order_acquire))
            {
                s_lastSlotTick = GetTickCount64();
                if (Inventory::SetAllSlotSizes(st.invSlotSize != 0, st.invSlotSizeVal))
                {
                    g_slotApplied    = (st.invSlotSize != 0);
                    g_slotAppliedVal = st.invSlotSizeVal;
                    Inventory::ForceRefresh();
                }
            }
            if (st.invSlotSize && !g_commitActive.load(std::memory_order_acquire))
            {
                const ULONGLONG now = GetTickCount64();
                const ULONGLONG cadence = Player::Ready() ? 500 : 2000;
                if (now - s_lastSlotTick >= cadence)
                {
                    s_lastSlotTick = now;
                    if (Inventory::SetAllSlotSizes(true, st.invSlotSizeVal))
                    {
                        g_slotApplied    = true;
                        g_slotAppliedVal = st.invSlotSizeVal;
                    }
                }
            }
            else if (g_slotApplied)
            {
                if (Inventory::SetAllSlotSizes(false, 0))
                {
                    g_slotApplied = false;
                    Inventory::ForceRefresh();
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

        // Called from the tick: if the cache is cold and we know the client
        // pack, start a background resolve. Never blocks.
        void PrimePackCopiesFromTick()
        {
            if (g_packCopyCount.load(std::memory_order_acquire) > 0) return;
            if (g_packCopiesBusy.load(std::memory_order_acquire)) return;
            const uintptr_t ch = CurrentHolder();
            if (ch < kMinPointer) return;
            uintptr_t cbk = 0; uint32_t cbn = 0;
            if (!ReadPtr(ch + kOff_InvHolder_Buckets, &cbk) || cbk < kMinPointer ||
                !Read32(ch + kOff_InvHolder_Count, &cbn) || !cbn || cbn >= 4096) return;
            for (uint32_t bi = 0; bi < cbn; ++bi)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(cbk + static_cast<uintptr_t>(bi) * 8, &b) || b < kMinPointer) continue;
                if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
                uintptr_t cslots = 0; uint16_t ccount = 0;
                if (ReadPtr(b + kOff_InvBucket_Slots, &cslots) && cslots >= kMinPointer &&
                    Read16(b + kOff_InvBucket_Count, &ccount) && ccount)
                {
                    const uint64_t gen = g_packCopiesGen.load(std::memory_order_acquire);
                    try { std::thread([cslots, ccount, gen]
                          { ResolvePackCopiesWorker(cslots, ccount, gen); }).detach(); }
                    catch (...) {}
                }
                break;
            }
        }

    bool Inventory::IsTransactionActive()
    {
        return g_commitActive.load(std::memory_order_acquire);
    }

        // --- Live-memory add watcher (pure reads, no hooks) ------------------
        // The game's own add funnel never passes through the two functions we
        // can hook on this TU, and hooking them crashed startup. So instead of
        // intercepting the call, WATCH ITS RESULT: the per-bucket registry
        // vector (*(bucket+0x28) -> +0x210 array / +0x218 count) grows by one
        // entry per real add, and the slot array grows with it. Polling both
        // and diffing names the exact bookkeeping our manual write skips.
        struct AddWatchState
        {
            uintptr_t holder = 0;
            uintptr_t bucket = 0;
            uintptr_t regArray = 0;
            uint32_t  regCount = 0;
            uint16_t  slotCount = 0;
            bool      primed = false;
        };
        void WatchGameAdds(const char* realm, uintptr_t holder)
        {
            static AddWatchState s_client{}, s_server{};
            static int s_dumps = 0;
            if (s_dumps >= 12 || holder < kMinPointer) return;
            AddWatchState& st = (realm[0] == 's') ? s_server : s_client;
            if (st.holder != holder)
            {
                st = {};
                st.holder = holder;
            }
            // Resolve the pack bucket (type 1 = Character) directly.
            uintptr_t buckets = 0; uint32_t n = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) ||
                !Read32(holder + kOff_InvHolder_Count, &n) || !buckets || !n) return;
            uintptr_t packBucket = 0;
            for (uint32_t i = 0; i < n; ++i)
            {
                uintptr_t b = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                uint16_t t = 0;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) { packBucket = b; break; }
            }
            if (!packBucket) return;
            st.bucket = packBucket;

            uint16_t slots = 0;
            Read16(packBucket + kOff_InvBucket_Count, &slots);
            uintptr_t reg = 0, regArr = 0;
            uint32_t regCount = 0;
            if (ReadPtr(packBucket + 0x28, &reg) && reg >= kMinPointer)
            {
                ReadPtr(reg + 0x210, &regArr);
                Read32(reg + 0x218, &regCount);
            }
            if (!st.primed)
            {
                st.primed = true;
                st.slotCount = slots;
                st.regArray = regArr;
                st.regCount = regCount;

                return;
            }
            const bool grew = (slots > st.slotCount) || (regCount > st.regCount);
            if (!grew) { st.slotCount = slots; st.regCount = regCount; st.regArray = regArr; return; }

            ++s_dumps;


            st.slotCount = slots;
            st.regCount = regCount;
            st.regArray = regArr;
        }


    void Inventory::Tick()
    {
        if (!InventoryWritesAllowed()) return;
        static std::atomic_flag busy = ATOMIC_FLAG_INIT;
        if (busy.test_and_set(std::memory_order_acquire)) return;
        __try
        {
            // One SEH frame per feature. A recurring fault in any scan/helper
            // used to abort the whole impl every tick - live-caught on TU
            // 2.04.02: Add Item still ran (first in the impl) while Stack/Slot
            // Size silently stopped applying. Isolating the frames keeps the
            // other features alive and makes the broken one obvious in logs.
            __try { MaterializeQueuedItemDefs(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            __try { RunPendingAdd(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            __try { InventoryTickTracker(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            // Live-memory add watcher: pure reads, catches the game's own adds
            // (buy/loot) so our manual write can replay their bookkeeping.
            __try
            {
                static ULONGLONG s_nextWatch = 0;
                const ULONGLONG nowW = GetTickCount64();
                if (nowW >= s_nextWatch)
                {
                    s_nextWatch = nowW + 250;
                    const uintptr_t ch = CurrentHolder();
                    if (ch) WatchGameAdds("client", ch);
                    const uintptr_t sh = ServerHolder();
                    if (sh && sh != ch) WatchGameAdds("server", sh);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
            __try { InventoryTickRepair(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            __try { InventoryTickStackSlots(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        __finally { busy.clear(std::memory_order_release); }
    }
    namespace
    {
        // Write the quantity of the slot in the SERVER-authority holder that
        // mirrors a given client slot. The two holders are position-perfect
        // mirrors (same bucket index / slot index / typeId), so the fast path
        // is a direct [bucketIdx][slotIdx] hit, verified by typeId. If that
        // ever fails to line up, fall back to the unique slot in the server
        // holder with the same typeId AND the same pre-edit quantity (which
        // disambiguates one stack from another of the same item). Returns true
        // only when a matching server slot was actually written.
        bool WriteServerMirror(uint32_t bucketIdx, uint16_t slotIdx,
                               uint16_t typeId, int64_t oldQty, int64_t value)
        {
            uintptr_t sh = ServerHolder();
            if (!HolderLooksValid(sh))
            {
                Candidate snap[kMaxCandidates] = {};
                const int n = SnapshotCandidates(snap);
                const uintptr_t clientH = CurrentHolder();
                for (int i = 0; i < n; ++i)
                {
                    uintptr_t ch = snap[i].holder ? snap[i].holder : HolderForContainer(snap[i].container);
                    if (ch && ch != clientH && HolderLooksValid(ch))
                    {
                        sh = ch;
                        break;
                    }
                }
            }
            if (!HolderLooksValid(sh)) return false;

            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(sh + kOff_InvHolder_Buckets, &buckets)) return false;
            if (!Read32(sh + kOff_InvHolder_Count, &bcount)) return false;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return false;

            // Fast path: the mirrored position.
            if (bucketIdx < bcount)
            {
                uintptr_t bucket = 0;
                if (ReadPtr(buckets + static_cast<uintptr_t>(bucketIdx) * 8, &bucket) && bucket >= kMinPointer)
                {
                    uintptr_t slots = 0;
                    uint16_t  scount = 0;
                    if (ReadPtr(bucket + kOff_InvBucket_Slots, &slots) && slots >= kMinPointer &&
                        Read16(bucket + kOff_InvBucket_Count, &scount) && slotIdx < scount)
                    {
                        const uintptr_t slot = slots + static_cast<uintptr_t>(slotIdx) * SlotStride();
                        uint16_t tid = 0;
                        if (Read16(slot + kOff_InvSlot_TypeId, &tid) && tid == typeId)
                            return Write64(slot + kOff_InvSlot_Quantity, value);
                    }
                }
            }

            // Fallback: unique (typeId, oldQty) match anywhere in the server holder.
            uintptr_t hitSlot = 0;
            int hits = 0;
            for (uint32_t b = 0; b < bcount && hits < 2; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;
                uintptr_t slots = 0;
                uint16_t  scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;
                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    int64_t  q   = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid != typeId) continue;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &q) || q != oldQty) continue;
                    hitSlot = slot;
                    if (++hits >= 2) break; // ambiguous - give up rather than edit the wrong stack
                }
            }
            if (hits == 1 && hitSlot)
                return Write64(hitSlot + kOff_InvSlot_Quantity, value);
            return false;
        }

        // Address of the slot at (bucketIdx, slotIdx) in a holder, but only if
        // that slot's typeId equals wantType (pass kInvSlot_EmptyType to demand
        // an empty target, or a real typeId to demand a specific item). Returns
        // 0 if the position is out of range or the typeId doesn't match - the
        // two holders are position-perfect mirrors, so this doubles as the
        // "same slot in the other holder" lookup.
        uintptr_t SlotByPos(uintptr_t holder, uint32_t bucketIdx, uint16_t slotIdx,
                            uint16_t wantType)
        {
            if (!HolderLooksValid(holder)) return 0;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount)) return 0;
            if (buckets < kMinPointer || bucketIdx >= bcount) return 0;
            uintptr_t bucket = 0;
            if (!ReadPtr(buckets + static_cast<uintptr_t>(bucketIdx) * 8, &bucket) ||
                bucket < kMinPointer) return 0;
            uintptr_t slots  = 0;
            uint16_t  scount = 0;
            if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) return 0;
            if (!Read16(bucket + kOff_InvBucket_Count, &scount) || slotIdx >= scount) return 0;
            const uintptr_t slot = slots + static_cast<uintptr_t>(slotIdx) * SlotStride();
            uint16_t tid = 0;
            if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid != wantType) return 0;
            return slot;
        }
    }

    // Quantity-only propagation into every parallel pack copy (defined near
    // SyncMirrorRowAt below; SetQuantity in the editor path needs it first).
    void PropagateQtyToCopies(uintptr_t clientRow, uint16_t slotIdx,
                              uint16_t typeId, int64_t value);

    bool Inventory::SetQuantity(int st, int cat, int idx, int64_t value)
    {
        if (!InventoryWritesAllowed()) return false;
        Item* ip = ItemAt(st, cat, idx);
        if (!ip) return false;
        if (value < 0) value = 0;
        Item& it = *ip;

        // The client mirror (what the list is built from) must take the write.
        if (!Write64(it.slot + kOff_InvSlot_Quantity, value)) return false;
        g_inventoryMutation.fetch_add(1, std::memory_order_release);

        // ...and the server authority, or a per-frame reconcile reverts it.
        // Best-effort: if the server holder has not been captured yet (no
        // inventory transaction this session), the edit still shows but will
        // not persist - Persisted() lets the UI warn about that.
        WriteServerMirror(it.bucketIdx, it.slotIdx, it.typeId, it.qty, value);

        // ...and every PARALLEL pack copy. Live-proven 2026-11-12: the client
        // row said qty=2 while the save copy (found by the 5-anchor scan at
        // the same index) still said 4 - the game UI reads ITS copy and the
        // edit looked like a no-op. Same multi-copy truth the add path
        // already respects; the index mapping is identical. The propagation
        // helper lives next to SyncMirrorRowAt (PropagateQtyToCopies).
        if (it.slot >= kMinPointer)
            PropagateQtyToCopies(it.slot, it.slotIdx, it.typeId, value);

        it.qty = value; // reflect immediately until next Refresh
        g_inventoryMutation.fetch_add(1, std::memory_order_release);
        return true;
    }

    bool Inventory::EditsPersist()
    {
        return HolderLooksValid(CurrentHolder()) || HolderLooksValid(ServerHolder());
    }

    // --- Bridges for the dye editor (dye.cpp) -------------------------------
    // Narrow re-exports of internals the dye module needs: item naming for its
    // equipped-slot list, and the character/realm plumbing for reaching each
    // realm's equip component (dual-realm, same rules as the add path - see
    // the comments on RealmFlagAddr / ServerHolder above).
    bool Inventory::NameForTypeId(uint16_t typeId, char* out, size_t n)
    {
        if (DisplayNameForType(typeId, out, n)) return true;
        char key[64]{ 0 };
        if (KeyForType(typeId, key, sizeof(key)))
        {
            Prettify(key, out, n);
            return true;
        }
        return false;
    }

    bool Inventory::IconForTypeId(uint16_t typeId, char* out, size_t n)
    {
        if (n) out[0] = 0;
        return IconForType(typeId, out, n);
    }

    // The two realms' player CHARACTERS. What this file calls a "container" is
    // the character actor itself - the engine's own inventory lookup is
    // *(*(actor + 0x68) + 0xB8) (IDB sub_1CDE460), the very walk
    // HolderForContainer already does - so these are the same objects the
    // holder plumbing above resolves, handed over one step earlier. dye.cpp
    // needs the actor rather than the holder because equipment does not live
    // in a holder at all (see the dye note in offsets.h).
    uintptr_t Inventory::ClientCharacterAddr()
    {
        // Prioritize the live controlled player
        const uintptr_t liveOwner = Player::GetControlledOwner();
        if (liveOwner >= kMinPointer && IsLiveCharacter(liveOwner))
            return liveOwner;

        const uintptr_t c = ResolveClientContainer();
        return IsLiveCharacter(c) ? c : 0;
    }

    uintptr_t Inventory::ServerCharacterAddr()
    {
        ServerHolder(); // resolves/re-validates g_serverContainer as a side effect
        const uintptr_t c = g_serverContainer.load(std::memory_order_acquire);
        return IsLiveCharacter(c) ? c : 0;
    }

    // Identify character identity from a raw EQUIP COMPONENT's equipped items.
    // 0 = Kliff / Default, 1 = Damiane, 2 = Oongka, -1 = unrecognized.
    // Split out from IdentifyCharacterFromEquip below so the LIVE render
    // component (the equip-batch hook's capture, which has no container to
    // walk from) can be identified too - that is what makes
    // ActivePlayerCharacterIdx() correct in Chapter 4: Royal Oath /
    // OneHandRapier on the live component is the one Damiane signal that does
    // not depend on any container walk succeeding. The shared table validator
    // keeps identity and both editors on the same descriptor and stride.
    // NOTE: named ...CharacterIdentity (not ...CharacterComp) so it can never
    // collide with the Inventory::IdentifyCharacterFromComp re-export below -
    // an unqualified call inside that member would otherwise resolve to the
    // member itself and recurse forever.
    // TU 2.04: the characterinfo resolver is virtualized, so no code references its
    // name. Its global sits among the other table globals and is recognized by data:
    // row 0's key is "Kliff". Rows load with the world, hence the throttled retry.
    static uintptr_t ResolveCharacterTable()
    {
        if (g_characterTableGlobal) return g_characterTableGlobal;
        if (ModernInfo())
        {
            g_characterTableGlobal = FindTableGlobal("characterinfo");
            return g_characterTableGlobal;
        }
        static ULONGLONG s_lastTry = 0;
        const ULONGLONG now = GetTickCount64();
        if (!g_itemTableGlobal || now - s_lastTry < 2000) return 0;
        s_lastTry = now;
        for (uintptr_t g = g_itemTableGlobal - 0x400; g <= g_itemTableGlobal + 0x400; g += 8)
        {
            uintptr_t table = 0, def = 0, key = 0, text = 0;
            InfoTableView view{};
            char name[8]{};
            if (ReadPtr(g, &table) && table >= kMinPointer &&
                ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014) && view.count > 0 && view.count <= 65536 &&
                (def = view.Row(0)) >= kMinPointer &&
                ReadPtr(def, &key) && key >= kMinPointer &&
                ReadPtr(key, &text) && text >= kMinPointer &&
                ReadCString(text, name, sizeof(name)) && strcmp(name, "Kliff") == 0)
            {
                g_characterTableGlobal = g;
                LOG_OK("inventory: table 'characterinfo' resolved by row data -> %p", reinterpret_cast<void*>(g));
                return g;
            }
        }
        return 0;
    }

    static int IdentifyCharacterIdentity(uintptr_t comp)
    {
        const EquipTableDesc table = ReadNativeEquipmentTable(comp);
        if (!table.valid) return -1;

        __try
        {
            // Self-validating back-reference (comp+0x08 -> owning actor)
            uintptr_t owner = 0;
            if (!ReadPtr(comp + kOff_EquipComp_Owner, &owner) || owner < kMinPointer) return -1;

            if (core::GetGameVersion().revision >= 3400)
                return ReadNativeCharacterIdentity(owner, ResolveCharacterTable(), 0, ModernInfo());
            if (core::GetGameVersion().revision >= 2800)
                return ReadNativeCharacterIdentity(owner, g_characterTableGlobal);

            // TU 2.02 owner+50 is an entity ID, not a party index. A nested
            // subcontainer's coincidental 1..3 must not override its gear identity.
            uint32_t pIdx = 0;
            if (core::GetGameVersion().revision < 2800 &&
                Read32(owner + kOff_Owner_PartyIndex, &pIdx) && pIdx >= 1 && pIdx <= 3)
                return static_cast<int>(pIdx - 1);

            uintptr_t nestedOwner = 0;
            if (core::GetGameVersion().revision < 2800 &&
                ReadPtr(owner + kOff_Owner_Actor, &nestedOwner) && nestedOwner >= kMinPointer)
            {
                if (Read32(nestedOwner + kOff_Owner_PartyIndex, &pIdx) && pIdx >= 1 && pIdx <= 3)
                    return static_cast<int>(pIdx - 1);
            }

            // Never infer identity from Player's cache: Player calls this while
            // discovering those very handles, and old aliases survive reloads.
            const uintptr_t array = table.array;
            const uint32_t count = table.count;
            const uintptr_t stride = table.stride;

            auto ContainsCi = [](const char* haystack, const char* needle) -> bool {
                if (!haystack || !needle || !*needle) return false;
                const size_t nlen = strlen(needle);
                for (; *haystack; ++haystack)
                {
                    if (_strnicmp(haystack, needle, nlen) == 0)
                        return true;
                }
                return false;
            };

            // Mount gear must not provide a protagonist identity.
            for (uint32_t i = 0; i < count; ++i)
            {
                const uintptr_t entry = array + static_cast<uintptr_t>(i) * stride;
                uint16_t tid = 0;
                if (!Read16(entry + kOff_InvSlot_TypeId, &tid) || tid == kInvSlot_EmptyType || tid == 0) continue;
                char key[96] = "";
                if (KeyForType(tid, key, sizeof(key)) && key[0] != 0)
                {
                    if (ContainsCi(key, "Chamfron") || ContainsCi(key, "Champron") ||
                        ContainsCi(key, "Barding") || ContainsCi(key, "Saddle") ||
                        ContainsCi(key, "Stirrup") || ContainsCi(key, "Exclaire"))
                        return -1;
                }
            }

            for (uint32_t i = 0; i < count; ++i)
            {
                const uintptr_t entry = array + static_cast<uintptr_t>(i) * stride;
                uint16_t tid = 0;
                if (!Read16(entry + kOff_InvSlot_TypeId, &tid) || tid == kInvSlot_EmptyType || tid == 0) continue;

                // Direct TypeID recognition (fast, zero memory overhead)
                // Damiane (1): Demian_OneHandRapier (200901 / row 6142), Royal Oath (53935), Demenissian Hero's Musket (6324), White Wind Rapier (6382), rapier line
                if (tid == 6142 || tid == 53935 || tid == 6324 || tid == 6382 || tid == 6041 || tid == 5306 || tid == 5300 ||
                    tid == 5297 || tid == 5277 || tid == 3463 || (tid >= 5450 && tid <= 5468) ||
                    (tid >= 5270 && tid <= 5310) || (tid >= 6320 && tid <= 6330) || (tid >= 6380 && tid <= 6390))
                    return 1;
                // Oongka (2)
                if (tid == 6560 || tid == 6042 || tid == 6305 || (tid >= 6550 && tid <= 6570) ||
                    tid == 6636 || (tid >= 6630 && tid <= 6645) ||
                    tid == 2299 || tid == 3740 || (tid >= 3762 && tid <= 3777) ||
                    (tid >= 1090 && tid <= 1094) || tid == 1390)
                    return 2;
                // Kliff (0)
                if (tid == 6303 || tid == 6040 || (tid >= 5330 && tid <= 5350))
                    return 0;

                char key[96] = "";
                const bool hasKey = KeyForType(tid, key, sizeof(key)) && key[0] != 0;
                char locName[96] = "";
                const bool hasName = Inventory::NameForTypeId(tid, locName, sizeof(locName)) && locName[0] != 0;

                if (hasKey || hasName)
                {
                    // Damiane (1): Exclusive weapons, rapiers, Spencer, Dewhaven, Rivenheim, Royal Oath
                    if (ContainsCi(key, "Damian") || ContainsCi(key, "Demian") || ContainsCi(key, "Demeniss") ||
                        ContainsCi(key, "OneHandRapier") || ContainsCi(key, "Rapier") ||
                        ContainsCi(key, "RoyalOath") || ContainsCi(key, "Royal_Oath") ||
                        ContainsCi(key, "Spencer") || ContainsCi(key, "Dewhaven") ||
                        ContainsCi(key, "WhiteWind") || ContainsCi(key, "White_Wind") ||
                        ContainsCi(key, "Rivenheim") ||
                        ContainsCi(key, "Hwando") || ContainsCi(key, "DualBlade") ||
                        ContainsCi(locName, "Damiane") || ContainsCi(locName, "Demian") ||
                        ContainsCi(locName, "Spencer") || ContainsCi(locName, "Dewhaven"))
                        return 1; // Damiane

                    // Oongka (2): Exclusive Oongka armor sets, Tynion, Valortread, Belkandor, Ashen Wolf, Brass Warden, Kuku Rocket
                    if (ContainsCi(key, "Oongka") || ContainsCi(key, "OOngka") || ContainsCi(key, "Tynion") ||
                        ContainsCi(key, "Rocket_BackPack") || ContainsCi(key, "Rocket_Helm") ||
                        ContainsCi(key, "Valortread") || ContainsCi(key, "Belkandor") ||
                        ContainsCi(key, "Ashen_Wolf") || ContainsCi(key, "AshenWolf") ||
                        ContainsCi(key, "Brass_Warden") || ContainsCi(key, "BrassWarden") ||
                        ContainsCi(key, "Item_Fist_Oongka") || ContainsCi(key, "Dev_Red_Dragon_Oongka") ||
                        ContainsCi(key, "GiantHammer") || ContainsCi(key, "Giant_Hammer") ||
                        ContainsCi(key, "HeavyPlate") || ContainsCi(key, "HeavyArmor") ||
                        ContainsCi(key, "OOngka_Daeil_Band") || ContainsCi(locName, "Oongka"))
                        return 2; // Oongka

                    // Kliff (0): Darkness King, Balgran, Aeserion, Fated Shadow, Drake Shield, Icewing, Longsword
                    if (ContainsCi(key, "Kliff") || ContainsCi(key, "DarknessKing") || ContainsCi(key, "Darkness_King") ||
                        ContainsCi(key, "Balgran") || ContainsCi(key, "Aeserion") ||
                        ContainsCi(key, "FatedShadow") || ContainsCi(key, "Fated_Shadow") ||
                        ContainsCi(key, "DrakeShield") || ContainsCi(key, "Drake_Shield") ||
                        ContainsCi(key, "Icewing") || ContainsCi(key, "OneHandSword") ||
                        ContainsCi(key, "OneHandShield") || ContainsCi(key, "OneHandBow") ||
                        ContainsCi(locName, "Kliff"))
                        return 0; // Kliff
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return -1;
        }

        return -1;
    }

    // Container/Actor/Owner-level wrapper: walk to the equip component and identify.
    int Inventory::IdentifyCharacterFromEquip(uintptr_t container)
    {
        if (container < kMinPointer) return -1;

        // 1. Authoritative party index on container
        uint32_t partyIdx = 0;
        if (core::GetGameVersion().revision < 2800 &&
            Read32(container + kOff_Owner_PartyIndex, &partyIdx) && partyIdx >= 1 && partyIdx <= 3)
            return static_cast<int>(partyIdx - 1);

        uintptr_t nestedOwner = 0;
        if (core::GetGameVersion().revision < 2800 &&
            ReadPtr(container + kOff_Owner_Actor, &nestedOwner) && nestedOwner >= kMinPointer)
        {
            if (Read32(nestedOwner + kOff_Owner_PartyIndex, &partyIdx) && partyIdx >= 1 && partyIdx <= 3)
                return static_cast<int>(partyIdx - 1);
        }

        // A raw component is accepted only after the shared table validator.
        const int directId = IdentifyCharacterIdentity(container);
        if (directId >= 0) return directId;

        uintptr_t sub = 0, comp = 0;

        // Direct component on actor: actor + 0x38
        if (ReadPtr(container + 0x38, &comp) && comp >= kMinPointer)
        {
            const int id = IdentifyCharacterIdentity(comp);
            if (id >= 0) return id;
        }

        uintptr_t nestedActor = 0;
        if (ReadPtr(container + kOff_Owner_Actor, &nestedActor) && nestedActor >= kMinPointer)
        {
            if (ReadPtr(nestedActor + 0x38, &comp) && comp >= kMinPointer)
            {
                const int id = IdentifyCharacterIdentity(comp);
                if (id >= 0) return id;
            }
        }

        // 1. Direct Actor container: actor + 0x68 -> sub, sub + 0x38 / 0x168 -> comp
        if (ReadPtr(container + kOff_Container_Sub, &sub) && sub >= kMinPointer)
        {
            if (ReadPtr(sub + kOff_Sub_EquipComp, &comp) && comp >= kMinPointer)
            {
                const int id = IdentifyCharacterIdentity(comp);
                if (id >= 0) return id;
            }
            if (ReadPtr(sub + 0x168, &comp) && comp >= kMinPointer)
            {
                const int id = IdentifyCharacterIdentity(comp);
                if (id >= 0) return id;
            }
        }

        // 2. Owner entity: owner + 0x68 -> actor, actor + 0x68 -> sub, sub + 0x38 / 0x168 -> comp
        if (nestedActor >= kMinPointer)
        {
            if (ReadPtr(nestedActor + kOff_Container_Sub, &sub) && sub >= kMinPointer)
            {
                if (ReadPtr(sub + kOff_Sub_EquipComp, &comp) && comp >= kMinPointer)
                {
                    const int id = IdentifyCharacterIdentity(comp);
                    if (id >= 0) return id;
                }
                if (ReadPtr(sub + 0x168, &comp) && comp >= kMinPointer)
                {
                    const int id = IdentifyCharacterIdentity(comp);
                    if (id >= 0) return id;
                }
            }
        }

        return -1;
    }

    uintptr_t Inventory::FindEquipComp(uintptr_t entity)
    {
        if (entity < kMinPointer) return 0;
        uintptr_t comp = 0;
        if (ReadPtr(entity + 0x38, &comp) && comp >= kMinPointer && IdentifyCharacterIdentity(comp) >= 0)
            return comp;

        uintptr_t sub = 0;
        if (ReadPtr(entity + kOff_Container_Sub, &sub) && sub >= kMinPointer)
        {
            if (ReadPtr(sub + kOff_Sub_EquipComp, &comp) && comp >= kMinPointer)
                return comp;
            if (ReadPtr(sub + 0x168, &comp) && comp >= kMinPointer)
                return comp;
        }
        uintptr_t nestedActor = 0;
        if (ReadPtr(entity + kOff_Owner_Actor, &nestedActor) && nestedActor >= kMinPointer)
        {
            if (ReadPtr(nestedActor + 0x38, &comp) && comp >= kMinPointer && IdentifyCharacterIdentity(comp) >= 0)
                return comp;
            if (ReadPtr(nestedActor + kOff_Container_Sub, &sub) && sub >= kMinPointer)
            {
                if (ReadPtr(sub + kOff_Sub_EquipComp, &comp) && comp >= kMinPointer)
                    return comp;
                if (ReadPtr(sub + 0x168, &comp) && comp >= kMinPointer)
                    return comp;
            }
        }
        return 0;
    }

    int Inventory::IdentifyCharacterFromComp(uintptr_t comp)
    {
        return IdentifyCharacterIdentity(comp);
    }

    // Identity of the LIVE on-screen protagonist (-1 = unknown). The client
    // container leads; when its walk fails or carries no recognizable gear,
    // the render component captured by the equip-batch hook is scanned - the
    // game updates that component on every dress-up, so while playing Damiane
    // it holds her weapons even if nothing on the container side cooperates.
    static int LiveCharacterIdentity()
    {
        const uintptr_t clientC = Inventory::ClientCharacterAddr();
        if (clientC)
        {
            const int ident = Inventory::IdentifyCharacterFromEquip(clientC);
            if (ident >= 0) return ident;
        }
        const uintptr_t liveComp = Dye::HookedClientComp();
        uintptr_t owner = 0;
        if (liveComp && clientC && ReadPtr(liveComp + kOff_EquipComp_Owner, &owner) && owner == clientC)
        {
            const int ident = IdentifyCharacterIdentity(liveComp);
            if (ident >= 0) return ident;
        }
        return -1;
    }

    // Every container that positively identifies as `index`, most-trusted
    // first: the live client container leads ONLY when its equipped gear
    // really belongs to this character. The old behaviour handed it out for
    // Kliff unconditionally, so while playing Damiane in Chapter 4 Kliff's
    // editor silently received HER container - the root cause of Kliff's menu
    // showing her equipment and of her dyes landing on his slot. Everything
    // after the live container is identified by equipped-gear signature
    // before it may represent the character. Used by CharacterAddr and by the
    // per-character multi-copy syncs, which must never touch another
    // character's containers again.
    int Inventory::CharacterAddrs(int index, uintptr_t* out, int maxCount)
    {
        if (index < 0 || index > 2 || !out || maxCount <= 0) return 0;
        int n = 0;

        auto addMatch = [&](uintptr_t c) {
            if (c < kMinPointer) return;
            for (int i = 0; i < n; ++i)
                if (out[i] == c) return;
            if (n < maxCount) out[n++] = c;
        };

        const uintptr_t clientC = ResolveClientContainer();
        if (clientC && IdentifyCharacterFromEquip(clientC) == index)
            addMatch(clientC);

        // 1. Direct party actor and owner for this character
        const uintptr_t act = Player::GetActor(index);
        if (act) addMatch(act);
        const uintptr_t own = Player::GetOwner(index);
        if (own) addMatch(own);

        // Candidate containers from genuine character sources (includes server containers)
        uintptr_t candidates[64] = {};
        int candCount = 0;

        auto addCand = [&](uintptr_t c) {
            if (c < kMinPointer || c == clientC) return;
            for (int i = 0; i < candCount; ++i)
                if (candidates[i] == c) return;
            if (candCount < 64) candidates[candCount++] = c;
        };

        // 2. Filtered CharacterManager list scan (only entities with matching PartyIndex)
        const uintptr_t charMgrGlobal = Player::GetCharMgrGlobal();
        if (charMgrGlobal >= kMinPointer)
        {
            uintptr_t p = 0, mgr = 0, data = 0;
            if (ReadPtr(charMgrGlobal, &p) && p >= kMinPointer &&
                ReadPtr(p, &mgr) && mgr >= kMinPointer)
            {
                uint32_t cCount = 0;
                // Layout: data at +0xB8, count at +0xC0 (authoritative on TU 2.00 & TU 2.01 per Cheat Engine Table v5.0)
                if (ReadPtr(mgr + kOff_CharMgr_ListData, &data) && data >= kMinPointer &&
                    Read32(mgr + kOff_CharMgr_ListCount, &cCount) && cCount > 0 && cCount <= kCharList_MaxCount)
                {
                    for (uint32_t i = 0; i < cCount; ++i)
                    {
                        uintptr_t candOwner = 0;
                        if (ReadPtr(data + static_cast<uintptr_t>(i) * 8, &candOwner) && candOwner >= kMinPointer)
                        {
                            uint32_t pIdx = 0;
                            if (Read32(candOwner + kOff_Owner_PartyIndex, &pIdx) && pIdx == static_cast<uint32_t>(index + 1))
                            {
                                addCand(candOwner);
                                uintptr_t candAct = 0;
                                if (ReadPtr(candOwner + kOff_Owner_Actor, &candAct) && candAct >= kMinPointer)
                                    addCand(candAct);
                            }
                        }
                    }
                }
            }
        }

        // 3. Commit-hook snapshot candidates (FALLBACK only)
        Candidate snap[kMaxCandidates] = {};
        const int snapN = SnapshotCandidates(snap);
        for (int i = 0; i < snapN; ++i)
        {
            // Offscreen data comes from current manager/profile roots, never a
            // merely readable capture left behind by a previous save.
            if (IsLiveCharacter(snap[i].container) &&
                HolderForContainer(snap[i].container) == snap[i].holder)
                addCand(snap[i].container);
        }

        // Accept only candidates whose equipped gear identifies as `index`
        for (int i = 0; i < candCount; ++i)
        {
            if (IdentifyCharacterFromEquip(candidates[i]) == index)
                addMatch(candidates[i]);
        }

        return n;
    }

    uintptr_t Inventory::CharacterAddr(int index)
    {
        if (index < 0 || index > 2) return 0;

        // For companion indices (1 = Damiane, 2 = Oongka), prioritize live 3D actor if currently spawned
        if (index > 0 && index < 3)
        {
            const uintptr_t partyAct = Player::GetActor(index);
            if (partyAct >= kMinPointer)
            {
                return partyAct;
            }
            const uintptr_t partyOwn = Player::GetOwner(index);
            if (partyOwn >= kMinPointer)
            {
                return partyOwn;
            }
        }

        uintptr_t matches[16] = {};
        const int n = CharacterAddrs(index, matches, 16);
        if (n > 0)
        {
            return matches[0];
        }

        // Fallback: the tracked party actor or owner for a companion.
        if (index > 0 && index < 3)
        {
            const uintptr_t partyOwn = Player::GetOwner(index);
            if (partyOwn >= kMinPointer)
            {
                const int id = IdentifyCharacterFromEquip(partyOwn);
                if (id == index || id < 0) return partyOwn;
            }
        }

        return 0;
    }

    int Inventory::ActivePlayerCharacterIdx()
    {
        const int pIdx = Player::GetActiveCharacterIdx();
        if (pIdx >= 0 && pIdx <= 2)
            return pIdx;
        const int ident = LiveCharacterIdentity();
        if (ident >= 0) return ident;
        return -1; // Loading/unknown must not silently select Kliff.
    }


    bool Inventory::SwitchRealm(uint8_t value, RealmState& previous)
    {
        previous = {};
        if (!InventoryWritesAllowed()) return false;
        const uintptr_t heapFlag = RealmHeapFlagAddr();
        if (!heapFlag) return false;
        return detail::SwitchRealmBytes(heapFlag, RealmGlobalsFlagAddr(heapFlag), value, previous);
    }

    bool Inventory::RestoreRealm(const RealmState& previous)
    {
        if (!previous.heapFlag) return false;
        return detail::RestoreRealmBytes(previous);
    }

    bool Inventory::HasNotificationContext()
    {
        const uintptr_t heapFlag = RealmHeapFlagAddr();
        if (!heapFlag || core::GetGameVersion().revision < 4014 || heapFlag < kTls_RealmHeap_TU207)
            return false;
        const uintptr_t tls = heapFlag - kTls_RealmHeap_TU207;
        uint8_t globalsVal = 0;
        uintptr_t serializer = 0;
        // Native PacketA16 publisher requires server-realm globals (TLS+0x1FB == 1)
        // AND a live engine notification serializer at TLS+0x260.
        return RawRead8(tls + kTls_RealmGlobals_TU207, &globalsVal) && globalsVal == 1 &&
               RawReadPtr(tls + 0x260, &serializer) && serializer != 0;
    }

    namespace
    {
        // --- Add item: the game's own create path (see offsets.h) ------------
        uintptr_t BucketForType(uintptr_t holder, uint16_t type)
        {
            if (type == kInvSlot_EmptyType || !HolderLooksValid(holder)) return 0;
            uintptr_t buckets = 0;
            uint32_t count = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer ||
                !Read32(holder + kOff_InvHolder_Count, &count) || count == 0 || count > 4096)
                return 0;
            for (uint32_t i = 0; i < count; ++i)
            {
                uintptr_t bucket = 0;
                uint16_t bucketType = kInvSlot_EmptyType;
                if (ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &bucket) && bucket >= kMinPointer &&
                    Read16(bucket + kOff_InvBucket_Type, &bucketType) && bucketType == type)
                    return bucket;
            }
            return 0;
        }


        // The holder bucket this item belongs in, chosen the way the game
        // chooses it: the item def's own default storage vs bucket+0x10.
        uintptr_t BucketForItem(uintptr_t holder, uintptr_t def)
        {
            uint16_t want = 0;
            // TU 2.00.00 (PE rev >= 2625): BucketType confirmed at ItemDef+0x428
            // by binary analysis of InvHolderInsert (VA 0x142091150) and
            // InvCommitPlacement (VA 0x141DF9CF0) - both read def+0x428 then
            // compare with bucket+0x10. 225 hits across binary vs 7 for +0x420.
            // TU 1.17/1.18: BucketType at ItemDef+0x418 (game's own bucket lookup).
            // Legacy TU <= 1.16: +0x42 (66).
            const uintptr_t bucketOff = core::GetItemDefBucketTypeOffset();
            if (!Read16(def + bucketOff, &want) || want == 0 || want > 64)
            {
                if (!Read16(def + 66, &want) || want == 0 || want > 64)
                    want = 1; // Default to main bag storage (type 1 = Character)
            }

            uintptr_t buckets = 0;
            uint32_t  n = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &n) || !n || n > 4096) return 0;

            for (uint32_t i = 0; i < n; ++i)
            {
                uintptr_t b = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b)) break;
                if (b < kMinPointer) continue;
                uint16_t t = 0;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == want) return b;
            }

            // Fallback: search for bucket with type == 1 (main bag)
            for (uint32_t i = 0; i < n; ++i)
            {
                uintptr_t b = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b)) break;
                if (b < kMinPointer) continue;
                uint16_t t = 0;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) return b;
            }

            // Fallback: return first valid bucket
            for (uint32_t i = 0; i < n; ++i)
            {
                uintptr_t b = 0;
                if (ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b) && b >= kMinPointer) return b;
            }
            return 0;
        }

        // The instance-id allocator for a container. Every added item needs an
        // id from here: an item without one is what bricked a save under the
        // old fabricate-a-slot design, so callers MUST treat 0 as "refuse".
        uintptr_t IdAllocator(uintptr_t container)
        {
            uintptr_t tagObj = 0;
            if (!ReadPtr(container + kOff_Owner_TypeDesc, &tagObj) || tagObj < kMinPointer) return 0;
            uint8_t tag = 0;
            if (!Read8(tagObj + 1, &tag)) return 0;
            uintptr_t owner = container;
            const bool needsPossessor = ModernInfo() ? tag != 0 : (tag & 0xF7) != 0;
            if (needsPossessor &&
                (!ReadPtr(container + kOff_Owner_Possessor, &owner) || owner < kMinPointer))
                return 0;
            uintptr_t sub = 0, alloc = 0;
            if (!ReadPtr(owner + kOff_Container_Sub, &sub) || sub < kMinPointer) return 0;
            if (!ReadPtr(sub + kOff_Sub_IdAllocator, &alloc) || alloc < kMinPointer) return 0;
            return alloc;
        }

        bool IsWearableGear(const char* key)
        {
            if (!key || !*key) return false;
            constexpr const char* excluded[] = {
                "Money", "Silver", "Gold", "Pack", "Chest", "Reward", "Potion", "Food", "Material",
                "Stone", "Ore", "Herb", "Seed", "Cell", "Artifact", "Scroll", "Book", "Token",
                "Item_Skill", "Ticket", "Feed", "Meat", "Fish", "Dish", "Document", "Notice",
                "Letter", "Diary", "Report", "Recipe", "Key", "Quest", "Map", "Trade", "Goods",
                "Cargo", "Crate", "Unpack", "Prop", "Doll", "Toy", "Figurine", "Statue",
                "Ceramic", "Vase", "Jar", "Goblet", "Bowl", "Candelabra", "Decor", "Breakable"
            };
            for (const char* word : excluded) if (ContainsSubstringCi(key, word)) return false;
            constexpr const char* equipment[] = {
                "Sword", "Shield", "Bow", "Armor", "Helm", "Helmet", "Cloak", "Glove", "Boot",
                "Shoe", "Ring", "Necklace", "Earring", "Belt", "Axe", "Mace", "Hammer", "Spear",
                "Dagger", "Rapier", "Barding", "Saddle", "Chamfron", "Stirrup", "Mask", "Visione",
                "Costume", "Outfit", "Headgear", "Lantern", "Weapon", "Equip", "Plate"
            };
            for (const char* word : equipment) if (ContainsSubstringCi(key, word)) return true;
            return false;
        }

        // Build + plan + commit + free, with the realm already switched by the
        // caller. POD locals only: __try/__except is illegal in a function that
        // needs unwinding, which is also why the realm save/restore lives one
        // level up rather than in an RAII guard.



        int AddInRealm(uintptr_t holder, uintptr_t container, uintptr_t bucket,
                       uint16_t typeId, int64_t qty, int64_t id, uintptr_t def, const char* realm)
        {
            if (!core::GetGameVersion().isSupported ||
                (core::GetGameVersion().revision > 4014 && core::GetGameVersion().revision != 4090)) return 0;
            const bool tu204 = core::GetGameVersion().revision >= 3400;
            const bool tu207 = ModernInfo();
            if (tu207 && (!oItemValueCtor || !oItemValueDtor || !oHolderInsert || !oCommitPlacement207 ||
                !oBucketTypeForItem || !oHolderPlacementFlag || !oFreePlacements)) return 0;
            if (tu207 && (!HolderLooksValid(holder) || HolderForContainer(container) != holder)) return 0;
            alignas(16) uint8_t itemVal[kItemVal_Size] = {}; // ZEROED: the ctor
            // leaves holes (+0x0C, +0x3A, +0x54, +0x8A..) that would otherwise
            // reach the live slot - the game only gets away with an
            // uninitialised buffer because it copy-constructs first.
            uintptr_t arr[2] = {};  // input vector {ptr, count@8, cap@12}
            uintptr_t out[3] = {};  // placement vector {ptr, count@8, cap@12}
            int err = 0;
            volatile int committed = 0;
            volatile int firstErr2 = 0;      // first failing commit's error code
            volatile uint32_t nPlaced = 0;   // placements the planner produced
            volatile bool built = false, planned = false, excepted = false;

            if (!tu207)
            {
                RepairUsedSlots(holder);
                uint16_t used = 0, maxS = 0;
                if (Read16(bucket + kOff_InvBucket_UsedSlots, &used) &&
                    Read16(bucket + kOff_InvBucket_MaxSlots, &maxS) && used >= maxS)
                {
                    const uint16_t targetCap = (used + 64 > 1460) ? 1460 : static_cast<uint16_t>(used + 64);
                    ApplySlotCapToHolder(holder, true, targetCap);
                }
            }

            __try
            {
                if (oItemValueCtor)
                {
                    oItemValueCtor(itemVal, &typeId, qty);
                    built = true;
                    *reinterpret_cast<int64_t*>(itemVal + kOff_ItemVal_InstanceId) = id;
                    if (tu204 && !tu207) *reinterpret_cast<uint16_t*>(itemVal + kOff_ItemVal_Subtype) = 0;
                }
                else
                {
                    memset(itemVal, 0, sizeof(itemVal));
                    built = true;
                    *reinterpret_cast<int64_t*>(itemVal + kOff_ItemVal_InstanceId) = id;
                    *reinterpret_cast<uint16_t*>(itemVal + kOff_InvSlot_TypeId)   = typeId;
                    *reinterpret_cast<int64_t*>(itemVal + kOff_InvSlot_Quantity) = qty;
                    if (def)
                    {
                        uint16_t sub = 0;
                        if (Read16(def + 0x218, &sub))
                            *reinterpret_cast<uint16_t*>(itemVal + kOff_ItemVal_Subtype) = sub;
                        uint16_t maxD = 0;
                        if (Read16(def + 0x400, &maxD) && maxD > 0)
                        {
                            *reinterpret_cast<uint16_t*>(itemVal + 0x40) = maxD;
                            *reinterpret_cast<uint16_t*>(itemVal + 0x42) = maxD;
                        }
                        *reinterpret_cast<uint16_t*>(itemVal + 0xA0) = 1;
                    }
                }

                arr[0] = reinterpret_cast<uintptr_t>(itemVal);
                reinterpret_cast<uint32_t*>(arr)[2] = 1; // count
                reinterpret_cast<uint32_t*>(arr)[3] = 1; // capacity - MUST be set:
                // the planner deep-copies this vector, and an uninitialised
                // capacity corrupts the heap (a delayed, misleading crash).

                planned = true; // zero-initialized output is cleaned even if the planner faults
                if (tu204)
                    oHolderInsert(reinterpret_cast<void*>(bucket), &err,
                                  reinterpret_cast<void*>(container), arr, 0, out, 0, 0, 1);
                else
                    oHolderInsert(reinterpret_cast<void*>(holder), &err,
                                  reinterpret_cast<void*>(container), arr, 0, out, 1, 1, 0);

                if (err == 0)
                {
                    const uintptr_t p0 = out[0];
                    const uint32_t  n  = reinterpret_cast<uint32_t*>(out)[2];
                    nPlaced = n;
                    const uintptr_t placementStride = core::GetPlacementStride();
                    const uintptr_t slotIdxOffset   = core::GetPlacementSlotIdxOffset();
                    const bool placementsValid = !tu207 || (n > 0 && n <= 8192 &&
                        info_keys_detail::Span(p0, size_t{n} * placementStride));
                    if (!placementsValid) err = -1;
                    for (uint32_t i = 0; placementsValid && i < n && p0 >= kMinPointer; ++i)
                    {
                        const uintptr_t p = p0 + static_cast<uintptr_t>(i) * placementStride;
                        const uint16_t slotIdx =
                            *reinterpret_cast<uint16_t*>(p + slotIdxOffset);
                        int err2 = 0;
                        if (tu207)
                        {
                            uint16_t placementType = 0;
                            if (!Read16(p + kOff_InvSlot_TypeId, &placementType)) break;
                            uint16_t bucketType = kInvSlot_EmptyType;
                            oBucketTypeForItem(reinterpret_cast<void*>(holder), &bucketType, placementType, 0);
                            const uintptr_t targetBucket = BucketForType(holder, bucketType);
                            if (!targetBucket) break;
                            const uint8_t flag = oHolderPlacementFlag(reinterpret_cast<void*>(holder));
                            oCommitPlacement207(reinterpret_cast<void*>(targetBucket), &err2,
                                                reinterpret_cast<void*>(p), slotIdx, flag);
                            if (err2 == 0) ++committed;
                            else if (!firstErr2) firstErr2 = err2;
                            continue;
                        }
                        if (tu204)
                        {
                            oCommitPlacement4(reinterpret_cast<void*>(holder), &err2,
                                              reinterpret_cast<void*>(p), slotIdx);
                            if (err2 == 0) ++committed;
                            else if (!firstErr2) firstErr2 = err2;
                            continue;
                        }
                        struct DummyVec { void* ptr = nullptr; uint32_t count = 0; uint32_t cap = 0; };
                        DummyVec dummy1{}, dummy2{};
                        oCommitPlacement(reinterpret_cast<void*>(holder), &err2, nullptr,
                                         reinterpret_cast<void*>(p), slotIdx, 0, &dummy1, &dummy2);
                        if (err2 == 0)
                        {
                            ++committed;
                            uintptr_t slots = 0;
                            if (ReadPtr(bucket + kOff_InvBucket_Slots, &slots) && slots >= kMinPointer)
                            {
                                const uintptr_t committedSlot = slots + static_cast<uintptr_t>(slotIdx) * core::GetSlotStride();
                                Write16(committedSlot + 0xA0, 1);
                                Write64(committedSlot + 0x30, -1);
                                Write32(committedSlot + 0x8C, 0xFFFFFFFF);
                                uint16_t maxD = 1000;
                                if (def && Read16(def + 0x400, &maxD) && maxD > 0)
                                {
                                    Write16(committedSlot + 0x40, maxD);
                                    Write16(committedSlot + 0x42, maxD);
                                }
                                if (def)
                                {
                                    uint16_t sub = 0;
                                    if (Read16(def + 0x218, &sub))
                                        Write16(committedSlot + kOff_ItemVal_Subtype, sub);
                                }
                            }
                        }
                        else if (!firstErr2) firstErr2 = err2;
                    }
                }

                // Direct container placement fallback:
                // If the native planner failed (err != 0) or produced no placements, place directly into bucket's slots
                // Never on TU 2.04: a hand-placed slot skips the native bookkeeping.
                if (!tu204 && committed == 0 && bucket >= kMinPointer)
                {
                    uintptr_t slots = 0;
                    uint16_t scount = 0;
                    if (ReadPtr(bucket + kOff_InvBucket_Slots, &slots) && slots >= kMinPointer &&
                        Read16(bucket + kOff_InvBucket_Count, &scount) && scount > 0)
                    {
                        const uintptr_t stride = SlotStride();
                        bool stacked = false;

                        // 1. Stack into existing slot if same typeId
                        for (uint16_t i = 0; i < scount; ++i)
                        {
                            const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                            uint16_t sTid = 0;
                            if (Read16(s + kOff_InvSlot_TypeId, &sTid) && sTid == typeId)
                            {
                                int64_t curQty = 0;
                                if (Read64(s + kOff_InvSlot_Quantity, &curQty) && curQty > 0)
                                {
                                    Write64(s + kOff_InvSlot_Quantity, curQty + qty);
                                    stacked = true;
                                    ++committed;
                                    break;
                                }
                            }
                        }

                        // 2. If not stacked, place into first empty slot
                        if (!stacked)
                        {
                            for (uint16_t i = 0; i < scount; ++i)
                            {
                                const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                                uint16_t sTid = 0;
                                if (!Read16(s + kOff_InvSlot_TypeId, &sTid) || sTid == 0 || sTid == kInvSlot_EmptyType)
                                {
                                    const size_t copyBytes = (stride < sizeof(itemVal)) ? stride : sizeof(itemVal);
                                    memcpy(reinterpret_cast<void*>(s), itemVal, copyBytes);
                                    Write16(s + kOff_InvSlot_TypeId, typeId);
                                    Write64(s + kOff_InvSlot_Quantity, qty);
                                    Write64(s + kOff_ItemVal_InstanceId, id);
                                    Write16(s + 0xA0, 1);
                                    Write64(s + 0x30, -1);
                                    Write32(s + 0x8C, 0xFFFFFFFF);

                                    uint16_t maxD = 1000;
                                    if (def && Read16(def + 0x400, &maxD) && maxD > 0)
                                    {
                                        Write16(s + 0x40, maxD);
                                        Write16(s + 0x42, maxD);
                                    }
                                    if (def)
                                    {
                                        uint16_t sub = 0;
                                        if (Read16(def + 0x218, &sub))
                                            Write16(s + kOff_ItemVal_Subtype, sub);
                                    }

                                    uint16_t used = 0;
                                    if (Read16(bucket + kOff_InvBucket_UsedSlots, &used))
                                    {
                                        Write16(bucket + kOff_InvBucket_UsedSlots, used + 1);
                                    }
                                    ++committed;
                                    break;
                                }
                            }
                        }

                        if (committed > 0)
                        {
                            RepairUsedSlots(holder);
                        }
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { excepted = true; }

            // Log diagnostics so failures are visible in the log file.
            if (excepted)
                LOG_WARN("inventory: add[%s] tid=%u EXCEPTION in engine path (built=%d planned=%d committed=%d)",
                         realm, typeId, built ? 1 : 0, planned ? 1 : 0, committed);
            else if (!committed)
                LOG_WARN("inventory: add[%s] tid=%u FAILED: err=%d nPlaced=%u firstErr2=%d (built=%d planned=%d)",
                         realm, typeId, err, (unsigned)nPlaced, firstErr2, built ? 1 : 0, planned ? 1 : 0);

            // Freed in the target realm, exactly once each, whatever happened.
            if (planned) { __try { oFreePlacements(out); } __except (EXCEPTION_EXECUTE_HANDLER) { excepted = true; } }
            if (built && oItemValueDtor && (committed == 0 || tu204))
            { __try { oItemValueDtor(itemVal); } __except (EXCEPTION_EXECUTE_HANDLER) { excepted = true; } }
            return !excepted && committed > 0 && (!tu207 || (err == 0 && !firstErr2 && committed == nPlaced))
                ? committed : 0;
        }

        // One holder, switching the realm around the whole operation.
        bool AddIntoHolder(uintptr_t holder, bool serverRealm,
                           uint16_t typeId, int64_t qty, int64_t id, uintptr_t def)
        {
            const char* realm = serverRealm ? "server" : "client";
            uintptr_t container = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Container, &container) ||
                container < kMinPointer)
            {
                LOG_WARN("inventory: add[%s] %u: holder has no container", realm, typeId);
                return false;
            }
            const bool modern = ModernInfo();
            if (modern && (!oBucketTypeForItem || HolderForContainer(container) != holder)) return false;
            const uintptr_t legacyBucket = modern ? 0 : BucketForItem(holder, def);
            if (!modern && !legacyBucket) return false;

            Inventory::RealmState previous{};
            if (!Inventory::SwitchRealm(serverRealm ? 1 : 0, previous))
            {
                LOG_WARN("inventory: add[%s] %u: realm selectors unavailable", realm, typeId);
                return false;
            }

            int committed = 0;
            bool restored = false;
            __try
            {
                __try
                {
                    uintptr_t bucket = legacyBucket;
                    if (modern)
                    {
                        uint16_t type = kInvSlot_EmptyType;
                        oBucketTypeForItem(reinterpret_cast<void*>(holder), &type, typeId, 0);
                        bucket = BucketForType(holder, type);
                    }
                    if (bucket)
                        committed = AddInRealm(holder, container, bucket, typeId, qty, id, def, realm);
                }
                __except (EXCEPTION_EXECUTE_HANDLER) { committed = 0; }
            }
            __finally { restored = Inventory::RestoreRealm(previous); }
            return restored && committed > 0;
        }

        uintptr_t ResolveAddBucketInRealm(uintptr_t holder, uint16_t typeId, uint8_t realm)
        {
            Inventory::RealmState previous{};
            if (!Inventory::SwitchRealm(realm, previous)) return 0;
            uintptr_t bucket = 0;
            bool restored = false;
            __try
            {
                __try
                {
                    uint16_t type = kInvSlot_EmptyType;
                    oBucketTypeForItem(reinterpret_cast<void*>(holder), &type, typeId, 0);
                    bucket = BucketForType(holder, type);
                }
                __except (EXCEPTION_EXECUTE_HANDLER) { bucket = 0; }
            }
            __finally { restored = Inventory::RestoreRealm(previous); }
            return restored ? bucket : 0;
        }

        int64_t AllocateAuthorityItemId(uintptr_t container)
        {
            Inventory::RealmState previous{};
            if (!Inventory::SwitchRealm(1, previous)) return 0;
            int64_t id = 0;
            bool restored = false;
            __try
            {
                __try
                {
                    const uintptr_t allocator = IdAllocator(container);
                    if (allocator) id = _InterlockedIncrement64(
                        reinterpret_cast<volatile int64_t*>(allocator + kOff_IdAlloc_Counter));
                }
                __except (EXCEPTION_EXECUTE_HANDLER) { id = 0; }
            }
            __finally { restored = Inventory::RestoreRealm(previous); }
            return restored ? id : 0;
        }

        int64_t FindMaxInstanceId(uintptr_t holder)
        {
            if (holder < kMinPointer) return 0;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount) || bcount > 4096) return 0;

            int64_t maxId = 0;
            const uintptr_t stride = SlotStride();
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

                uintptr_t slots = 0;
                uint16_t  scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * stride;
                    uint16_t tid = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                    int64_t inst = 0;
                    if (Read64(slot + kOff_ItemVal_InstanceId, &inst) && inst > maxId && inst < 0x7FFFFFFFLL)
                        maxId = inst;
                }
            }
            return maxId;
        }

        // Pending request queue: the UI runs on the render thread, but this path calls
        // into engine code and must run on the game thread (Tick).
        struct AddRequest { uint16_t typeId; int64_t qty; };
        std::mutex              g_singleAddMutex;
        std::vector<AddRequest> g_singleAddQueue;
        std::atomic<int>        g_addState{0}; // mirrors Inventory::AddState

        // The one add, on the GAME thread: resolves both holders, allocates one
        // shared instance id from the authority, and stamps the item into
        // the server mirror then the client one.
        // Stack-merge fast path (ported from the proven Python tool): if the
        // item already exists as a stack in the pack, bump the quantity in the
        // client holder AND in the second copy found by the 5-anchor mirror
        // scan. No engine call, no new slot - and the change is live
        // immediately, which the ghost-holder path never achieved.
        // Find (or re-find) the mirror pack slots for the client pack. Index-
        // aligned to the client (proven live). Returns false if no mirror is
        // currently resolvable; g_mirrorHolder is refreshed by the background
        // scan and validated here on every use.
        // TU 2.04.04 (3549): the engine keeps MULTIPLE parallel copies of the
        // pack (proven live: 5 distinct groups, one per UI/shadow system).
        // A row written into only one copy is invisible to the others. This
        // collects every 0xC8-stride array that matches the client's
        // 5-anchor signature, client included.
        int ResolveAllPackCopies(uintptr_t clientPackSlots, uint16_t clientCount,
                                 uintptr_t* outSlots);

        int CachedPackCopies(uintptr_t clientPackSlots, uint16_t clientCount,
                             uintptr_t* outSlots)
        {
            const uint64_t gen = g_packCopiesGen.load(std::memory_order_acquire);
            int n = g_packCopyCount.load(std::memory_order_acquire);
            int ok = 0;
            for (int i = 0; i < n; ++i)
            {
                const uintptr_t c = g_packCopies[i].load(std::memory_order_acquire);
                if (c == clientPackSlots || c < kMinPointer) continue;
                // still the same array? first row must match client row0
                uint64_t a = 0, b = 0;
                if (!Read64(c, &a) || !Read64(clientPackSlots, &b) || a != b) continue;
                outSlots[ok++] = c;
            }
            if (ok == 0 && !g_packCopiesBusy.load(std::memory_order_acquire))
            {
                // find the client pack bucket slots for the worker
                try { std::thread([clientPackSlots, clientCount, gen]
                      { ResolvePackCopiesWorker(clientPackSlots, clientCount, gen); }).detach(); }
                catch (...) {}
            }
            return ok;
        }

        int ResolveAllPackCopies(uintptr_t clientPackSlots, uint16_t clientCount,
                                 uintptr_t* outSlots)
        {
            int n = 0;
            outSlots[n++] = clientPackSlots;
            const uintptr_t stride = SlotStride();
            struct Anchor { uint16_t idx; uint64_t id; };
            Anchor anchors[5]{}; int nA = 0;
            for (uint16_t i = 0; i < clientCount && nA < 5; i += 10)
            {
                uint64_t v = 0;
                if (!Read64(clientPackSlots + static_cast<uintptr_t>(i) * stride, &v)) break;
                if (v > 0 && v < 0x1000000) { anchors[nA++] = { i, v }; }
            }
            if (nA < 2) return n;

            MEMORY_BASIC_INFORMATION mbi{};
            // Window/budget fix (live-proven 2026-11-12): the game heap lives
            // at ~4.7 TB; the old window [1 TB, +6 GB scanned] never reached
            // it, so every copy scan returned 0 and adds/edits vanished.
            // Measured live: only ~4.3 GB is committed across [64 GB, 128 TB],
            // so a 48 GB scanned budget covers the whole heap comfortably.
            uintptr_t a = 0x1000000000ULL; uint64_t budget = 0xC00000000ULL, scanned = 0;
            while (a < 0x7FF000000000ULL && scanned < budget && n < kMaxPackCopies)
            {
                if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)))
                { a += 0x1000000ULL; continue; }
                const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                const size_t size = mbi.RegionSize;
                const bool containsClient = clientPackSlots >= base && clientPackSlots < base + size;
                if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                    mbi.Protect == PAGE_READWRITE && size >= stride * 2 &&
                    size <= 0x10000000 && !containsClient)
                {
                    static thread_local uint8_t* tbuf = nullptr; static size_t tcap = 0;
                    if (size > tcap) { free(tbuf); tbuf = static_cast<uint8_t*>(malloc(size)); tcap = tbuf ? size : 0; }
                    if (!tbuf) break;
                    if (!mem::ReadBytes(base, tbuf, size)) { a = base + size; continue; }
                    const uint8_t* p = tbuf; const size_t len = size;
                    for (size_t off = 0; off + stride + 8 <= len && n < kMaxPackCopies; off += 8)
                    {
                        uint64_t v0 = 0; memcpy(&v0, p + off, 8);
                        if (v0 != anchors[0].id) continue;
                        bool all = true;
                        for (int k = 1; k < nA; ++k)
                        {
                            const size_t o2 = off + static_cast<size_t>(anchors[k].idx - anchors[0].idx) * stride;
                            if (o2 + 8 > len) { all = false; break; }
                            uint64_t vk = 0; memcpy(&vk, p + o2, 8);
                            if (vk != anchors[k].id) { all = false; break; }
                        }
                        if (!all) continue;
                        const uintptr_t cand = base + off - static_cast<uintptr_t>(anchors[0].idx) * stride;
                        if (!LooksLikeSaveCopyRange(cand, clientPackSlots, clientCount)) continue;
                        bool dup = false;
                        for (int k = 0; k < n; ++k) if (outSlots[k] == cand) { dup = true; break; }
                        if (!dup) outSlots[n++] = cand;
                        break; // one match per region
                    }
                    scanned += size;
                }
                a = base + size;
                if (!size) a += 0x1000000ULL;
            }
            return n;
        }

        bool ResolveMirrorSlots(uintptr_t clientPackSlots, uint16_t clientCount,
                                uintptr_t* outSlots, uint16_t* outCount)
        {
            *outSlots = 0; *outCount = 0;
            if (!clientPackSlots || clientCount < 1) return false;

            // 1) cached holder still valid? (TUs where the mirror has an owner)
            uintptr_t mh = g_mirrorHolder.load(std::memory_order_acquire);
            if (LooksLikeSaveCopy(mh, clientPackSlots, clientCount))
            {
                uintptr_t buckets = 0; uint32_t n = 0;
                if (ReadPtr(mh + kOff_InvHolder_Buckets, &buckets) && buckets >= kMinPointer &&
                    Read32(mh + kOff_InvHolder_Count, &n) && n && n < 4096)
                {
                    for (uint32_t i = 0; i < n; ++i)
                    {
                        uintptr_t b = 0; uint16_t t = 0;
                        if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                        if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
                        if (ReadPtr(b + kOff_InvBucket_Slots, outSlots) &&
                            Read16(b + kOff_InvBucket_Count, outCount))
                            return true;
                    }
                }
            }

            // 2) 5-anchor scan for the bare array (no bucket needed - proven
            // live on TU 2.04: the save copy has NO owning holder). Exactly
            // the anchors ScanForMirror uses.
            const uintptr_t stride = SlotStride();
            struct Anchor { uint16_t idx; uint64_t id; };
            Anchor anchors[5]{}; int nA = 0;
            for (uint16_t i = 0; i < clientCount && nA < 5; i += 10)
            {
                uint64_t v = 0;
                if (!Read64(clientPackSlots + static_cast<uintptr_t>(i) * stride, &v)) break;
                if (v > 0 && v < 0x1000000) { anchors[nA++] = { i, v }; }
            }
            if (nA >= 2)
            {
                MEMORY_BASIC_INFORMATION mbi{};
                uintptr_t a = 0x1000000000ULL; uint64_t budget = 0xC00000000ULL, scanned = 0;
                while (a < 0x7FF000000000ULL && scanned < budget)
                {
                    if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)))
                    { a += 0x1000000ULL; continue; }
                    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                    const size_t size = mbi.RegionSize;
                    const bool containsClient = clientPackSlots >= base && clientPackSlots < base + size;
                    if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                        mbi.Protect == PAGE_READWRITE && size >= stride * 2 &&
                        size <= 0x10000000 && !containsClient)
                    {
                        static thread_local uint8_t* tbuf = nullptr; static size_t tcap = 0;
                        if (size > tcap) { free(tbuf); tbuf = static_cast<uint8_t*>(malloc(size)); tcap = tbuf ? size : 0; }
                        if (!tbuf) break;
                        if (!mem::ReadBytes(base, tbuf, size)) { a = base + size; continue; }
                        const uint8_t* p = tbuf; const size_t n = size;
                        for (size_t off = 0; off + stride + 8 <= n; off += 8)
                        {
                            uint64_t v0 = 0; memcpy(&v0, p + off, 8);
                            if (v0 != anchors[0].id) continue;
                            bool all = true;
                            for (int k = 1; k < nA; ++k)
                            {
                                const size_t o2 = off + static_cast<size_t>(anchors[k].idx - anchors[0].idx) * stride;
                                if (o2 + 8 > n) { all = false; break; }
                                uint64_t vk = 0; memcpy(&vk, p + o2, 8);
                                if (vk != anchors[k].id) { all = false; break; }
                            }
                            if (!all) continue;
                            const uintptr_t cand = base + off - static_cast<uintptr_t>(anchors[0].idx) * stride;
                            if (LooksLikeSaveCopyRange(cand, clientPackSlots, clientCount))
                            {
                                *outSlots = cand; *outCount = clientCount;
                                return true;
                            }
                        }
                        scanned += size;
                    }
                    a = base + size;
                    if (!size) a += 0x1000000ULL;
                }
            }
            return false;
        }

        // Full 0xC8 row copy client->mirror at the SAME index. Safe on a -1
        // (dropped) row: the copy re-arms the mirror row so save/load links
        // succeed. Returns false if the mirror row could not be written.
        bool SyncMirrorRowAt(uintptr_t clientPackSlots, uint16_t clientCount,
                             uint16_t idx, int* outCopies = nullptr)
        {
            if (outCopies) *outCopies = 0;
            // Cached copies only - the multi-GB scan never runs on the game
            // thread (it was the frame drop on every add). If the cache is
            // cold, CachedPackCopies kicks a background re-scan; the client
            // row is still written synchronously so the item is not lost.
            uintptr_t copies[kMaxPackCopies] = {};
            int n = CachedPackCopies(clientPackSlots, clientCount, copies);
            if (n == 0)
            {
                // Live-caught 2026-11-12 05:38: the background worker had not
                // filled the cache by the time the add ran, the row landed in
                // the client copy alone and the reconcile wiped it - "add
                // item stopped working". One SYNCHRONOUS bounded scan on
                // cold cache beats losing every item added in the first
                // minutes after a world load. The 5-anchor scan takes seconds;
                // run it once and cache the result through the same worker.
                const int sync = ResolveAllPackCopies(clientPackSlots, clientCount, copies);
                if (sync > 1)
                {
                    const uint64_t gen = g_packCopiesGen.load(std::memory_order_acquire);
                    for (int i = 1; i < sync; ++i)
                        g_packCopies[i - 1].store(copies[i], std::memory_order_release);
                    g_packCopyCount.store(sync - 1, std::memory_order_release);
                    (void)gen;
                    n = CachedPackCopies(clientPackSlots, clientCount, copies);
                }
            }
            const uintptr_t stride = SlotStride();
            const uintptr_t cSlot = clientPackSlots + static_cast<uintptr_t>(idx) * stride;
            uint8_t row[0xC8];
            if (!mem::ReadBytes(cSlot, row, sizeof(row))) return false;
            int ok = 0;
            for (int i = 0; i < n; ++i)
            {
                const uintptr_t mSlot = copies[i] + static_cast<uintptr_t>(idx) * stride;
                bool w = true;
                for (size_t bi = 0; bi < sizeof(row) && w; ++bi)
                    if (!Write8(mSlot + bi, row[bi])) w = false;
                if (w) ++ok;
            }
            if (outCopies) *outCopies = ok;
            return true; // client row is always written; copies may lag one add
        }

        // --- Realm-explicit pack append (2.04.08, live-proven 2026-11-12) ----
        // The "parallel copies" model was wrong. Measured on the running game
        // (pip 45528, 3.17 GiB swept): exactly ONE array image-wide carries the
        // pack's 5-anchor signature, and it is the SERVER holder's bucket. The
        // client holder owns a DIFFERENT array. So the old anchor scan was
        // writing into the server array and reporting it as a "copy", leaving
        // the client array untouched - which is exactly what the user saw:
        //   client bucket 0x3C4671D5130 -> slots 0x3C433F26000, used 157, slot138 EMPTY
        //   server bucket 0x3C5071E3300 -> slots 0x3C3FBDA2000, used 147, slot138 tid=6612
        // The item was live on the server and invisible in the client UI.
        //
        // Both realms own their own pack bucket and their own free-slot
        // cursor, so the append drives EACH holder separately: same item, each
        // at that holder's own first free row, used+1 on that holder's own
        // bucket. No scan, no cache, no cross-realm index assumption.
        struct PackTarget { uintptr_t holder; uintptr_t bucket; uintptr_t slots; uint16_t count; };

        bool FindPackTarget(uintptr_t holder, PackTarget* out)
        {
            if (holder < kMinPointer || !HolderLooksValid(holder)) return false;
            uintptr_t buckets = 0; uint32_t bn = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer ||
                !Read32(holder + kOff_InvHolder_Count, &bn) || !bn || bn > 4096) return false;
            for (uint32_t i = 0; i < bn; ++i)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
                uintptr_t slots = 0; uint16_t count = 0;
                if (!ReadPtr(b + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(b + kOff_InvBucket_Count, &count) || !count) continue;
                out->holder = holder; out->bucket = b; out->slots = slots; out->count = count;
                return true;
            }
            return false;
        }

        // Writes the constructed row into one holder's pack, at that holder's
        // own first free index. Returns the index used, or -1.
        int AppendRowToHolder(const PackTarget& t, const uint8_t* row, uintptr_t stride)
        {
            int freeIdx = -1;
            for (uint16_t i = 0; i < t.count; ++i)
            {
                const uintptr_t s = t.slots + static_cast<uintptr_t>(i) * stride;
                uint64_t inst = 0; uint16_t tid = 0;
                if (!Read64(s + kOff_ItemVal_InstanceId, &inst) ||
                    !Read16(s + kOff_InvSlot_TypeId, &tid)) continue;
                if (inst == 0xFFFFFFFFFFFFFFFF || tid == 0 || tid == kInvSlot_EmptyType)
                { freeIdx = i; break; }
            }
            if (freeIdx < 0) return -1;
            const uintptr_t dst = t.slots + static_cast<uintptr_t>(freeIdx) * stride;
            for (size_t bi = 0; bi < stride; ++bi)
                if (!Write8(dst + bi, row[bi])) return -1;
            uint16_t used = 0;
            if (Read16(t.bucket + kOff_InvBucket_UsedSlots, &used))
                Write16(t.bucket + kOff_InvBucket_UsedSlots, static_cast<uint16_t>(used + 1));
            return freeIdx;
        }

        // Direct slot-append with multi-copy propagation (rev >= 3460):
        // the native add path writes into a holder whose container is no
        // longer the live pack (proven: added InstIDs vanish), so instead we
        // construct the item with the engine's own value-ctor, place it into
        // the first free pack row, and copy that row into every parallel
        // pack copy. The row exists everywhere -> reconcile keeps it and the
        // UI sees it immediately.
        bool DirectSlotAppend(uint16_t typeId, int64_t qty, int64_t id, uintptr_t def,
                              const char** reason)
        {
            if (!oItemValueCtor) { *reason = "no value ctor"; return false; }

            // 1) client pack bucket, exactly like TryStackMerge
            const uintptr_t clientH = CurrentHolder();
            if (clientH < kMinPointer) { *reason = "no client holder"; return false; }
            uintptr_t cb = 0; uint32_t bn = 0;
            if (!ReadPtr(clientH + kOff_InvHolder_Buckets, &cb) || cb < kMinPointer ||
                !Read32(clientH + kOff_InvHolder_Count, &bn) || !bn || bn > 4096)
            { *reason = "no client buckets"; return false; }
            uintptr_t pack = 0;
            for (uint32_t i = 0; i < bn; ++i)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(cb + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) { pack = b; break; }
            }
            if (!pack) { *reason = "no pack bucket"; return false; }
            uintptr_t slots = 0; uint16_t count = 0;
            if (!ReadPtr(pack + kOff_InvBucket_Slots, &slots) || slots < kMinPointer ||
                !Read16(pack + kOff_InvBucket_Count, &count) || !count)
            { *reason = "no pack slots"; return false; }

            // 2) first free row (empty marker: inst == -1)
            const uintptr_t stride = SlotStride();
            int freeIdx = -1;
            for (uint16_t i = 0; i < count; ++i)
            {
                const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                uint64_t inst = 0; uint16_t tid = 0;
                if (!Read64(s + kOff_ItemVal_InstanceId, &inst) ||
                    !Read16(s + kOff_InvSlot_TypeId, &tid)) continue;
                if (inst == 0xFFFFFFFFFFFFFFFF || tid == 0 || tid == kInvSlot_EmptyType)
                { freeIdx = i; break; }
            }
            if (freeIdx < 0) { *reason = "no free slot"; return false; }

            // 3) construct the item with the engine's own ctor
            alignas(16) uint8_t itemVal[kItemVal_Size] = {};
            oItemValueCtor(itemVal, &typeId, qty);
            *reinterpret_cast<int64_t*>(itemVal + kOff_ItemVal_InstanceId) = id;
            *reinterpret_cast<uint16_t*>(itemVal + kOff_ItemVal_Subtype) = 0;
            if (def)
            {
                uint16_t maxD = 0;
                if (Read16(def + 0x400, &maxD) && maxD > 0)
                {
                    *reinterpret_cast<uint16_t*>(itemVal + 0x40) = maxD;
                    *reinterpret_cast<uint16_t*>(itemVal + 0x42) = maxD;
                }
                *reinterpret_cast<uint16_t*>(itemVal + 0xA0) = 1;
            }
            *reinterpret_cast<uint64_t*>(itemVal + 0x30) = 0xFFFFFFFFFFFFFFFF;
            *reinterpret_cast<uint32_t*>(itemVal + 0x8C) = 0xFFFFFFFF;

            // 4) write into the client row, then into the server row.
            const uintptr_t cSlot = slots + static_cast<uintptr_t>(freeIdx) * stride;
            for (size_t bi = 0; bi < stride; ++bi)
                if (!Write8(cSlot + bi, itemVal[bi])) { *reason = "client row write failed"; return false; }

            // 5) used-slots bookkeeping on the client pack bucket
            uint16_t used = 0;
            if (Read16(pack + kOff_InvBucket_UsedSlots, &used))
                Write16(pack + kOff_InvBucket_UsedSlots, static_cast<uint16_t>(used + 1));

            // 6) the SERVER realm owns its own pack array and its own free
            //    cursor. Writing only the client side leaves the item live on
            //    one realm and invisible on the other - live-caught today:
            //    client slot 138 empty, server slot 138 = the added shield.
            //    Each realm gets the same row at its own first free index.
            int serverIdx = -1;
            const uintptr_t serverH = ServerHolder();
            if (serverH && serverH != clientH)
            {
                PackTarget st{};
                if (FindPackTarget(serverH, &st))
                    serverIdx = AppendRowToHolder(st, itemVal, stride);
            }

            g_inventoryMutation.fetch_add(1, std::memory_order_release);
            char nm[64] = "";
            if (!DisplayNameForType(typeId, nm, sizeof(nm))) snprintf(nm, sizeof(nm), "Item #%u", typeId);
            LOG("inventory: direct-append %s x%lld -> client slot %d, server slot %d - live.",
                nm, static_cast<long long>(qty), freeIdx, serverIdx);
            return true;
        }

        bool TryStackMerge(uint16_t typeId, int64_t qty, const char** reason)
        {
            *reason = "";
            const uintptr_t clientH = CurrentHolder();
            if (clientH < kMinPointer) { *reason = "no client holder"; return false; }
            uintptr_t cb = 0; uint32_t bn = 0;
            if (!ReadPtr(clientH + kOff_InvHolder_Buckets, &cb) || cb < kMinPointer ||
                !Read32(clientH + kOff_InvHolder_Count, &bn) || !bn || bn > 4096)
            { *reason = "no client buckets"; return false; }
            uintptr_t pack = 0;
            for (uint32_t i = 0; i < bn; ++i)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(cb + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) { pack = b; break; }
            }
            if (!pack) { *reason = "no pack bucket"; return false; }
            uintptr_t slots = 0; uint16_t count = 0;
            if (!ReadPtr(pack + kOff_InvBucket_Slots, &slots) || slots < kMinPointer ||
                !Read16(pack + kOff_InvBucket_Count, &count) || !count)
            { *reason = "no pack slots"; return false; }

            // find an existing stack of this type
            int idx = -1; int64_t curQty = 0;
            const uintptr_t stride = SlotStride();
            for (uint16_t i = 0; i < count; ++i)
            {
                const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                uint16_t tid = 0; int64_t q = 0;
                if (!Read16(s + kOff_InvSlot_TypeId, &tid) || tid != typeId) continue;
                if (!Read64(s + kOff_InvSlot_Quantity, reinterpret_cast<uint64_t*>(&q)) || q <= 0) continue;
                idx = i; curQty = q; break;
            }
            if (idx < 0) { *reason = "no existing stack of this item"; return false; }

            // No mirror hunt: the server realm is reached explicitly below,
            // by holder. The old 5-anchor sweep here ran a multi-GB scan
            // synchronously on the game thread for an array that, on this TU,
            // belongs to the server holder anyway (live-proven 2026-11-12).
            const uintptr_t clientSlot = slots + static_cast<uintptr_t>(idx) * stride;

            // Overwrite the FULL 0xC8 row in the client, then mirror the same
            // row into the SERVER holder's own pack at the row holding the
            // same type. The realms own separate arrays and separate used
            // counters (proven live today), so a client-only bump leaves the
            // stack short on the realm the UI reads from.
            Write64(clientSlot + kOff_InvSlot_Quantity, static_cast<uint64_t>(curQty + qty));

            uint8_t row[0xC8];
            int serverQty = -1;
            const uintptr_t serverH = ServerHolder();
            if (serverH && serverH != clientH && mem::ReadBytes(clientSlot, row, sizeof(row)))
            {
                PackTarget st{};
                if (FindPackTarget(serverH, &st))
                {
                    for (uint16_t i = 0; i < st.count; ++i)
                    {
                        const uintptr_t s = st.slots + static_cast<uintptr_t>(i) * stride;
                        uint16_t tid = 0;
                        if (!Read16(s + kOff_InvSlot_TypeId, &tid) || tid != typeId) continue;
                        for (size_t bi = 0; bi < stride; ++bi)
                            if (!Write8(s + bi, row[bi])) break;
                        uint64_t sq = 0;
                        if (Read64(s + kOff_InvSlot_Quantity, &sq)) serverQty = static_cast<int>(sq);
                        break;
                    }
                }
            }

            const int64_t newClient = curQty + qty;
            g_inventoryMutation.fetch_add(1, std::memory_order_release);
            char nm[64] = "";
            if (!DisplayNameForType(typeId, nm, sizeof(nm))) snprintf(nm, sizeof(nm), "Item #%u", typeId);
            LOG("inventory: stack-merge %s +%lld (client %lld->%lld, server qty %d) - live.",
                nm, static_cast<long long>(qty),
                static_cast<long long>(curQty), static_cast<long long>(newClient), serverQty);
            return true;
        }

        bool CommitAdd(uint16_t typeId, int64_t qty)
        {
            const uint16_t revision = core::GetGameVersion().revision;
            if (!core::GetGameVersion().isSupported || (revision > 4014 && revision != 4090) ||
                !typeId || typeId == kInvSlot_EmptyType || qty <= 0)
            {
                LOG_WARN("inventory: add item %u x%lld - unsupported version or invalid queued request.", typeId, static_cast<long long>(qty));
                return false;
            }
            // Legacy raw merge/copy is never entered by the typed TU207 path.
            if (revision < 4014)
            {
                const char* mergeReason = "";
                if (TryStackMerge(typeId, qty, &mergeReason))
                {
                    g_addState.store(static_cast<int>(Inventory::AddState::Added), std::memory_order_release);
                    RefreshImpl(true);
                    return true;
                }
                LOG_INFO("inventory: stack-merge not applicable (%s) - using the native add path.",
                         mergeReason);
            }
            const bool nativeCommit = revision >= 4014
                ? oItemValueCtor && oItemValueDtor && oCommitPlacement207 && oHolderPlacementFlag && oBucketTypeForItem
                : revision >= 3400 ? oCommitPlacement4 != nullptr : oCommitPlacement != nullptr;
            const bool ready = oHolderInsert && nativeCommit && oFreePlacements && oNtQueryInfoThread;
            uintptr_t def = 0;
            const bool haveDef = DefForRow(g_itemTableGlobal, typeId, &def);
            NativeAddPair pair{};
            const bool modern = ModernInfo();
            const bool havePair = !modern || ResolveNativeAddPair(pair);
            const uintptr_t clientH = modern ? pair.client.holder : CurrentHolder();
            uintptr_t serverH = modern ? pair.server.holder : ServerHolder();
            if (!ready || !haveDef || !clientH || !havePair)
            {
                LOG_WARN("inventory: add item %u x%lld - not ready (ready=%d client=%p server=%p def=%p ctor=%d ins=%d commit=%d free=%d teb=%d pair=%d)",
                         typeId, static_cast<long long>(qty),
                         ready ? 1 : 0,
                         reinterpret_cast<void*>(clientH), reinterpret_cast<void*>(serverH),
                         reinterpret_cast<void*>(def),
                         oItemValueCtor ? 1 : 0, oHolderInsert ? 1 : 0, nativeCommit ? 1 : 0,
                         oFreePlacements ? 1 : 0, oNtQueryInfoThread ? 1 : 0, havePair ? 1 : 0);
                return false;
            }

            // For wearable equipment (weapons, armor, accessories), enforce qty = 1 so they can be equipped individually
            char itemKey[96] = "";
            if (!KeyForType(typeId, itemKey, sizeof(itemKey)) && ModernInfo())
            {
                LOG_WARN("inventory: add item %u x%lld - authored item key unavailable or stale.", typeId, static_cast<long long>(qty));
                return false;
            }

            if (IsWearableGear(itemKey))
            {
                qty = 1;
            }

            if (ModernInfo())
            {
                // TU2.07 never fabricates an instance ID, appends raw rows, or
                // falls back to a client-only item when authority is unknown.
                if (!NativeAddPairCurrent(pair) || !RealmHeapFlagAddr())
                {
                    LOG_WARN("inventory: add item %u - native owner pair stale or realm TLS unavailable.", typeId);
                    return false;
                }
                if (!ResolveAddBucketInRealm(serverH, typeId, 1) || !ResolveAddBucketInRealm(clientH, typeId, 0))
                {
                    LOG_WARN("inventory: add item %u - native storage routing unavailable in one realm.", typeId);
                    return false;
                }
                if (!NativeAddPairCurrent(pair))
                {
                    LOG_WARN("inventory: add item %u - native owner pair changed before ID allocation.", typeId);
                    return false;
                }
                const int64_t id = AllocateAuthorityItemId(pair.server.owner);
                if (id <= 0 || id <= FindMaxInstanceId(clientH) || id <= FindMaxInstanceId(serverH))
                {
                    LOG_WARN("inventory: add item %u - authority did not issue a new instance ID.", typeId);
                    return false;
                }
                if (!NativeAddPairCurrent(pair) || !AddIntoHolder(serverH, true, typeId, qty, id, def))
                {
                    LOG_WARN("inventory: add item %u - authority placement failed or owner pair changed.", typeId);
                    return false;
                }
                if (!NativeAddPairCurrent(pair) || !AddIntoHolder(clientH, false, typeId, qty, id, def))
                {
                    LOG_WARN("inventory: native add %u committed to authority but client placement failed.", typeId);
                    return false;
                }
                LOG_OK("inventory: native add %u x%lld committed in both realms (instance=%lld).",
                    typeId, static_cast<long long>(qty), static_cast<long long>(id));
                RefreshImpl(true);
                return true;
            }

            // Instance ID allocation
            uintptr_t authorityH = (serverH && serverH != clientH) ? serverH : clientH;
            uintptr_t serverC = 0;
            if (!ReadPtr(authorityH + kOff_InvHolder_Container, &serverC) || serverC < kMinPointer)
            {
                serverC = ResolveClientContainer();
            }
            uintptr_t alloc = IdAllocator(serverC);
            if (!alloc)
            {
                for (int c = 0; c < 3; ++c)
                {
                    const uintptr_t candChar = Inventory::CharacterAddr(c);
                    if (candChar)
                    {
                        alloc = IdAllocator(candChar);
                        if (alloc) break;
                    }
                }
            }
            int64_t maxClient = FindMaxInstanceId(clientH);
            int64_t maxServer = FindMaxInstanceId(serverH);
            int64_t maxExisting = (maxServer > maxClient) ? maxServer : maxClient;

            int64_t id = 0;
            if (alloc)
            {
                id = _InterlockedIncrement64(
                    reinterpret_cast<volatile int64_t*>(alloc + kOff_IdAlloc_Counter));
            }
            if (id <= maxExisting || id < 1000000)
            {
                static std::atomic<int64_t> s_seqId{0};
                int64_t cur = s_seqId.load();
                int64_t base = (cur > maxExisting) ? cur : maxExisting;
                if (base < 1000000) base = 1000000;
                id = base + 1;
                s_seqId.store(id);
            }

            // rev >= 3460 (TU 2.04.05+): the native add path writes into a
            // ghost holder (added InstIDs vanish from memory) - append the
            // row directly into the pack and propagate to every copy.
            if (core::GetGameVersion().revision >= 3460)
            {
                const char* appendReason = "";
                if (def && DirectSlotAppend(typeId, qty, id, def, &appendReason))
                {
                    g_addState.store(static_cast<int>(Inventory::AddState::Added), std::memory_order_release);
                    RefreshImpl(true);
                    return true;
                }
                LOG_INFO("inventory: direct-append not applicable (%s) - trying the native add path.",
                         appendReason);
            }

            // Server first if available and distinct, then client mirror
            bool okServer = false;
            if (serverH && serverH != clientH)
            {
                okServer = AddIntoHolder(serverH, /*serverRealm=*/true,  typeId, qty, id, def);
            }
            else if (!serverH)
            {
                static ULONGLONG s_lastServerSkip = 0;
                const ULONGLONG now = GetTickCount64();
                if (now - s_lastServerSkip > 5000)
                {
                    s_lastServerSkip = now;
                    LOG_WARN("inventory: add %u - server holder unresolved; client-only item will be wiped by the next server reconcile.",
                             typeId);
                }
            }
            if (!okServer)
            {
                serverH = ServerHolder();
                if (serverH && serverH != clientH)
                {
                    okServer = AddIntoHolder(serverH, /*serverRealm=*/true, typeId, qty, id, def);
                }
            }
            if (!okServer)
            {
                Candidate snap[kMaxCandidates] = {};
                const int n = SnapshotCandidates(snap);
                for (int i = 0; i < n; ++i)
                {
                    uintptr_t ch = snap[i].holder ? snap[i].holder : HolderForContainer(snap[i].container);
                    if (ch && ch != clientH && HolderLooksValid(ch))
                    {
                        if (AddIntoHolder(ch, /*serverRealm=*/true, typeId, qty, id, def))
                        {
                            okServer = true;
                            g_serverHolder.store(ch, std::memory_order_release);
                            if (snap[i].container) g_serverContainer.store(snap[i].container, std::memory_order_release);
                            break;
                        }
                    }
                }
            }
            const bool okClient = AddIntoHolder(clientH, /*serverRealm=*/false, typeId, qty, id, def);

            // CRASH FIX: a client-only row (no mirror twin) poisons the save.
            // After a successful native add, find the slot this instance id
            // landed in and copy the full row into the mirror at the same
            // index. If the mirror is not resolvable, log it - the row will
            // then only be safe after the next stack-merge repairs it.
            if (okClient)
            {
                uintptr_t cbk = 0; uint32_t cbn = 0;
                if (ReadPtr(clientH + kOff_InvHolder_Buckets, &cbk) && cbk >= kMinPointer &&
                    Read32(clientH + kOff_InvHolder_Count, &cbn) && cbn && cbn < 4096)
                {
                    for (uint32_t bi = 0; bi < cbn; ++bi)
                    {
                        uintptr_t b = 0; uint16_t t = 0;
                        if (!ReadPtr(cbk + static_cast<uintptr_t>(bi) * 8, &b) || b < kMinPointer) continue;
                        if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
                        uintptr_t cslots = 0; uint16_t ccount = 0;
                        if (!ReadPtr(b + kOff_InvBucket_Slots, &cslots) || cslots < kMinPointer ||
                            !Read16(b + kOff_InvBucket_Count, &ccount) || !ccount) continue;
                        const uintptr_t stride = SlotStride();
                        for (uint16_t i = 0; i < ccount; ++i)
                        {
                            uint64_t iid = 0;
                            if (!Read64(cslots + static_cast<uintptr_t>(i) * stride, &iid) || iid != id) continue;
                            // Mirror the freshly added row into the SERVER
                            // holder's own pack (same type, its own index).
                            // The anchor-scan "copies" model was wrong on this
                            // TU: the only array carrying the pack signature is
                            // the server's, so the realms are written explicitly.
                            int sidx = -1;
                            uint8_t nrow[0xC8];
                            const uintptr_t sH = ServerHolder();
                            if (sH && sH != clientH &&
                                mem::ReadBytes(cslots + static_cast<uintptr_t>(i) * stride, nrow, sizeof(nrow)))
                            {
                                PackTarget st{};
                                if (FindPackTarget(sH, &st))
                                    sidx = AppendRowToHolder(st, nrow, stride);
                            }
                            if (sidx >= 0)
                                LOG("inventory: new item %u synced into server slot %d (client slot %u) - save-safe.",
                                    typeId, sidx, static_cast<unsigned>(i));
                            else
                                LOG_WARN("inventory: new item %u (client slot %u) has NO server row - avoid saving until a stack-merge repairs it.",
                                         typeId, static_cast<unsigned>(i));
                            break;
                        }
                    }
                }
            }

            if (okClient || okServer)
            {
                char itemName[64] = "";
                if (!DisplayNameForType(typeId, itemName, sizeof(itemName)))
                    Prettify(itemKey, itemName, sizeof(itemName));
                LOG("inventory: Added %lldx '%s' (TypeID %u, InstID 0x%llX) [server=%d client=%d].",
                    static_cast<long long>(qty), itemName[0] ? itemName : itemKey, typeId,
                    static_cast<unsigned long long>(id), okServer ? 1 : 0, okClient ? 1 : 0);
                // Force a refresh from the game thread - Player::Ready() should be
                // true here since we just ran engine code successfully.
                RefreshImpl(true);
                return true;
            }

            // Both server and client add failed. Log bucket info for diagnosis.
            {
                uint16_t bucketWant = 0;
                const uintptr_t bucketOff = core::GetItemDefBucketTypeOffset();
                uintptr_t dbgDef = 0;
                if (DefForRow(g_itemTableGlobal, typeId, &dbgDef))
                    Read16(dbgDef + bucketOff, &bucketWant);
                LOG_WARN("inventory: add item %u x%lld FAILED (server=%d client=%d) bucketWant=%u clientH=%p serverH=%p",
                         typeId, static_cast<long long>(qty),
                         okServer ? 1 : 0, okClient ? 1 : 0,
                         bucketWant,
                         reinterpret_cast<void*>(clientH), reinterpret_cast<void*>(serverH));
            }
            return false;
        }

        uintptr_t FindSlotByInstanceHelper(uintptr_t holder, int64_t targetInstId)
        {
            if (holder < kMinPointer || targetInstId <= 0) return 0;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount) || bcount > 4096) return 0;

            const uintptr_t stride = SlotStride();
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

                uintptr_t slots = 0;
                uint16_t  scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * stride;
                    uint16_t tid = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                    int64_t inst = 0;
                    if (Read64(slot + kOff_ItemVal_InstanceId, &inst) && inst == targetInstId)
                        return slot;
                }
            }
            return 0;
        }

        // Bulk add ("add X of every item in a category"): the render thread queues
        // a whole batch at once, and the game thread drains it a few per Tick, so
        // hundreds of engine allocations never land in one frame. The counts latch
        // when the queue empties, for the UI to report a summary.
        std::mutex               g_bulkMutex;
        std::vector<AddRequest>  g_bulkQueue; // guarded by g_bulkMutex
        std::atomic<int>         g_bulkTotal{0};
        std::atomic<int>         g_bulkAdded{0};
        std::atomic<int>         g_bulkFailed{0};
        std::atomic<bool>        g_bulkActive{false};

        void RunBulkAdd()
        {
            if (!g_bulkActive.load(std::memory_order_acquire)) return;
            if (ModernInfo())
            {
                char probe[1]{}; bool pending = false;
                if (!ModernItemKey(0, probe, sizeof(probe), &pending) && pending) return;
            }

            // Drain a bounded slice per game tick so we never stutter the frame.
            // 4 adds per tick = 240/sec at 60 FPS - smooth, fast, safe.
            constexpr int kAddsPerTick = 4;
            for (int i = 0; i < kAddsPerTick; ++i)
            {
                AddRequest req{};
                {
                    std::lock_guard<std::mutex> lk(g_bulkMutex);
                    if (g_bulkQueue.empty()) break;
                    req = g_bulkQueue.back(); // order is irrelevant; pop the cheap end
                    g_bulkQueue.pop_back();
                }
                if (CommitAdd(req.typeId, req.qty))
                    g_bulkAdded.fetch_add(1, std::memory_order_relaxed);
                else
                    g_bulkFailed.fetch_add(1, std::memory_order_relaxed);
            }

            std::lock_guard<std::mutex> lk(g_bulkMutex);
            if (g_bulkQueue.empty())
                g_bulkActive.store(false, std::memory_order_release); // done; counts latch
        }

        // Runs on the GAME thread, from Tick().
        void RunPendingAdd()
        {
            bool havePending = g_bulkActive.load(std::memory_order_acquire);
            {
                std::lock_guard<std::mutex> lk(g_singleAddMutex);
                havePending = havePending || !g_singleAddQueue.empty();
            }
            if (havePending && ModernInfo())
            {
                char probe[1]{}; bool pending = false;
                if (!ModernItemKey(0, probe, sizeof(probe), &pending) && pending) return;
            }
            std::vector<AddRequest> toProcess;
            {
                std::lock_guard<std::mutex> lk(g_singleAddMutex);
                if (!g_singleAddQueue.empty())
                {
                    toProcess = std::move(g_singleAddQueue);
                    g_singleAddQueue.clear();
                }
            }

            for (const auto& req : toProcess)
            {
                const bool ok = CommitAdd(req.typeId, req.qty);
                g_addState.store(static_cast<int>(ok ? Inventory::AddState::Added : Inventory::AddState::Failed),
                                 std::memory_order_release);
            }
            RunBulkAdd();
        }

        void TryLoadItemInfoRow(uintptr_t table, uint32_t row)
        {
            if (!oItemInfoGetOrLoadRow || table < kMinPointer) return;
            __try
            {
                oItemInfoGetOrLoadRow(reinterpret_cast<void*>(table), row);
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        void MaterializeQueuedItemDefs()
        {
            if (!ModernInfo() || !oItemInfoGetOrLoadRow) return;
            EnsureTablesResolved();
            if (!g_itemTableGlobal) return;

            uint16_t ids[24]{};
            int n = 0;
            {
                std::lock_guard<std::mutex> lk(g_singleAddMutex);
                for (size_t i = 0; i < g_singleAddQueue.size() && n < 20; ++i)
                    ids[n++] = g_singleAddQueue[i].typeId;
            }
            if (g_bulkActive.load(std::memory_order_acquire))
            {
                std::lock_guard<std::mutex> lk(g_bulkMutex);
                const size_t sz = g_bulkQueue.size();
                for (size_t i = 0; i < 4 && i < sz && n < 24; ++i)
                    ids[n++] = g_bulkQueue[sz - 1 - i].typeId;
            }
            if (!n) return;

            uintptr_t table = 0;
            InfoTableView view{};
            if (!ReadPtr(g_itemTableGlobal, &table) || table < kMinPointer ||
                !ReadInfoTable(table, view, true))
                return;

            for (int i = 0; i < n; ++i)
            {
                const uint16_t tid = ids[i];
                if (!tid || tid == kInvSlot_EmptyType || tid >= view.count) continue;
                uintptr_t def = 0;
                if (DefForRow(g_itemTableGlobal, tid, &def)) continue;
                TryLoadItemInfoRow(table, static_cast<uint32_t>(tid));
            }
        }
    }

    // Quantity-only propagation into every parallel pack copy (definition of
    // the forward declaration above SetQuantity). Lives AFTER the anonymous
    // namespace that owns CachedPackCopies so the internal-linkage helpers
    // are visible; external linkage satisfies the game-scope declaration.
    // Live-proven 2026-11-12: the game's Item Editor UI reads ITS copy - a
    // qty edit that skipped the copies looked like a no-op (the client row
    // said 2, the save copy stayed 4). Cheap: cache read + one u16 type
    // check + one u64 write per copy.
    void PropagateQtyToCopies(uintptr_t clientRow, uint16_t slotIdx,
                              uint16_t typeId, int64_t value)
    {
        const uintptr_t stride = SlotStride();
        const uintptr_t packSlots = clientRow - static_cast<uintptr_t>(slotIdx) * stride;
        if (packSlots < kMinPointer) return;
        // The server realm keeps its own pack array; the edited quantity has to
        // land on the row holding the same type there, or the realms disagree
        // and the next reconcile overwrites the edit.
        const uintptr_t sH = ServerHolder();
        if (sH < kMinPointer || !HolderLooksValid(sH)) return;
        uintptr_t cb = 0; uint32_t bn = 0;
        if (!ReadPtr(sH + kOff_InvHolder_Buckets, &cb) || cb < kMinPointer ||
            !Read32(sH + kOff_InvHolder_Count, &bn) || !bn || bn > 4096) return;
        for (uint32_t i = 0; i < bn; ++i)
        {
            uintptr_t b = 0; uint16_t t = 0;
            if (!ReadPtr(cb + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
            if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
            uintptr_t slots = 0; uint16_t count = 0;
            if (!ReadPtr(b + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
            if (!Read16(b + kOff_InvBucket_Count, &count) || !count) continue;
            for (uint16_t s = 0; s < count; ++s)
            {
                const uintptr_t row = slots + static_cast<uintptr_t>(s) * stride;
                uint16_t mtid = 0;
                if (!Read16(row + kOff_InvSlot_TypeId, &mtid) || mtid != typeId) continue;
                Write64(row + kOff_InvSlot_Quantity, static_cast<uint64_t>(value));
                return;
            }
            return;
        }
    }

    namespace
    {
        // --- The item catalog -------------------------------------------------
        // The item table is static data: it cannot change while the game runs.
        // So unlike the inventory snapshot this is built ONCE and never
        // refreshed - which matters, because it walks thousands of rows and
        // resolves a name, icon and category for each.
        // Reuses the snapshot's own Item/Group types, so a catalog category is
        // literally the same structure as an inventory category - same labels,
        // same tab, same icon, same ordering rules.
        std::vector<Group> g_catalog;
        bool g_catalogBuilt = false;
        int  g_catalogDiagState = 0;
        uint64_t g_catalogKeyEpoch = 0;
        uintptr_t g_catalogWorld = 0, g_catalogTable = 0, g_catalogRows = 0;
        uint32_t g_catalogRowCount = 0;
        bool g_catalogNamesReady = false;
        uint32_t g_catalogNextRow = 0;
        ULONGLONG g_catalogLastSlice = 0;

        void BuildCatalog()
        {
            if (g_catalogBuilt && !ModernInfo()) return;
            EnsureTablesResolved();
            if (!g_itemTableGlobal)
            {
                if (g_catalogDiagState != 1)
                {
                    LOG_WARN("inventory: catalog wait - iteminfo resolver global is missing.");
                    g_catalogDiagState = 1;
                }
                return;
            }

            uintptr_t table = 0;
            if (!ReadPtr(g_itemTableGlobal, &table) || table < kMinPointer)
            {
                if (g_catalogDiagState != 2)
                {
                    LOG_WARN("inventory: catalog wait - iteminfo global=%p has no runtime table (value=%p).",
                             reinterpret_cast<void*>(g_itemTableGlobal), reinterpret_cast<void*>(table));
                    g_catalogDiagState = 2;
                }
                return;
            }
            InfoTableView view{};
            if (!ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014) || view.count == 0 || view.count > 65536)
            {
                if (g_catalogDiagState != 3)
                {
                    LOG_WARN("inventory: catalog wait - table=%p has no valid resident-row view.",
                             reinterpret_cast<void*>(table));
                    g_catalogDiagState = 3;
                }
                return;
            }
            if (ModernInfo())
            {
                char probe[1]{};
                const bool namesReady = ModernItemKey(0, probe, sizeof(probe));
                const uint64_t epoch = g_authoredItemEpoch.load(std::memory_order_acquire);
                const uintptr_t world = Player::GetControlledOwner();
                const bool current = g_catalogNamesReady == namesReady && g_catalogKeyEpoch == epoch && g_catalogWorld == world &&
                    g_catalogTable == table && g_catalogRows == view.rows && g_catalogRowCount == view.count;
                if (g_catalogBuilt && current) return;
                if (!current)
                {
                    g_catalog.clear();
                    g_catalogNextRow = 0;
                    g_catalogBuilt = false;
                }
                g_catalogNamesReady = namesReady;
                g_catalogKeyEpoch = epoch; g_catalogWorld = world;
                g_catalogTable = table; g_catalogRows = view.rows; g_catalogRowCount = view.count;
            }
            const uint32_t count = view.count;
            const ULONGLONG now = GetTickCount64();
            if (ModernInfo() && g_catalogNextRow && now - g_catalogLastSlice < 16) return;
            g_catalogLastSlice = now;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
            uint32_t named = 0;
            for (uint32_t row = g_catalogNextRow; row < count; ++row)
            {
                if (ModernInfo() && row != g_catalogNextRow && std::chrono::steady_clock::now() >= deadline)
                {
                    g_catalogNextRow = row;
                    return;
                }
                const uint16_t tid = static_cast<uint16_t>(row);
                if (tid == kInvSlot_EmptyType || tid == 0) continue;
                uintptr_t def = 0;
                if (!DefForRow(g_itemTableGlobal, tid, &def)) continue;

                Item it{};
                it.typeId = tid;
                // readable. Unlike the snapshot there is deliberately no
                // "Item #N" fallback: a row with no name at all is an internal
                // or unused definition, and listing it would just be noise.
                if (!DisplayNameForType(tid, it.name, sizeof(it.name)))
                {
                    if (!KeyForType(tid, it.key, sizeof(it.key))) continue;
                    Prettify(it.key, it.name, sizeof(it.name));
                }
                if (!it.name[0]) continue;
                if (!it.key[0] && !KeyForType(tid, it.key, sizeof(it.key))) it.key[0] = 0;
                if (!IconForType(tid, it.icon, sizeof(it.icon))) it.icon[0] = 0;
                if (!CategoryOfType(tid, &it.cat)) it.cat = kNoCategory;
                it.tier = TierOfType(tid);
                ++named;

                const char* catName = GetItemCategoryLabel(it);
                Group* g = nullptr;
                for (auto& cand : g_catalog)
                    if (SameGroup(cand, it, catName)) { g = &cand; break; }
                if (!g)
                {
                    Group ng{};
                    DescribeGroup(ng, it, catName);
                    g_catalog.push_back(std::move(ng));
                    g = &g_catalog.back();
                }
                g->items.push_back(it);
            }
            g_catalogNextRow = count;
            g_catalogBuilt = true;

            for (auto& g : g_catalog)
                std::sort(g.items.begin(), g.items.end(), [](const Item& a, const Item& b) {
                    return _stricmp(a.name, b.name) < 0;
                });
            // Category info / game tab order
            std::sort(g_catalog.begin(), g_catalog.end(), GroupBefore);
            LOG("inventory: catalog built - named=%u groups=%u.",
                static_cast<unsigned>(named), static_cast<unsigned>(g_catalog.size()));
        }

        Group* CatGroupAt(int cat)
        {
            BuildCatalog();
            return (g_catalogBuilt && cat >= 0 && cat < static_cast<int>(g_catalog.size())) ? &g_catalog[cat] : nullptr;
        }
    }

    bool Inventory::CatalogReady()
    {
        BuildCatalog();
        return g_catalogBuilt && !g_catalog.empty();
    }

    int Inventory::CatalogCategoryCount()
    {
        BuildCatalog();
        return g_catalogBuilt ? static_cast<int>(g_catalog.size()) : 0;
    }

    const char* Inventory::CatalogCategoryName(int cat)
    {
        const Group* g = CatGroupAt(cat);
        return g ? g->label : "";
    }

    const char* Inventory::CatalogCategoryTab(int cat)
    {
        const Group* g = CatGroupAt(cat);
        return g ? g->tab : "";
    }

    const char* Inventory::CatalogCategoryIcon(int cat)
    {
        const Group* g = CatGroupAt(cat);
        return g ? g->icon : "";
    }

    int Inventory::CatalogItemCount(int cat)
    {
        const Group* g = CatGroupAt(cat);
        return g ? static_cast<int>(g->items.size()) : 0;
    }

    bool Inventory::GetCatalogItem(int cat, int idx, ItemInfo* out)
    {
        if (!out) return false;
        const Group* g = CatGroupAt(cat);
        if (!g || idx < 0 || idx >= static_cast<int>(g->items.size())) return false;
        const Item& it = g->items[idx];
        out->name   = it.name;
        out->key    = it.key;
        out->icon   = it.icon;
        out->qty    = 0; // a catalog entry is a definition, not a stack
        out->typeId = it.typeId;
        out->tier   = it.tier;
        return true;
    }

    Inventory::LiveItemProbe Inventory::ProbeLiveItemByKey(const char* key, bool checkOwned)
    {
        LiveItemProbe probe{};
        if (!key || !key[0]) return probe;
        if (ModernInfo())
        {
            EnsureTablesResolved();
            ResolveItemInfoLazyLoader();
            probe.canLazyLoad = (oItemInfoGetOrLoadRow != nullptr);
            uint32_t actualKey = 0;
            const uintptr_t world = Player::GetControlledOwner();
            uint16_t row = UINT16_MAX;
            uintptr_t table = 0;
            if (!ResolveAuthoredInfoKey(InfoKeyTable::Item, key, actualKey) ||
                !ReadPtr(g_itemTableGlobal, &table) || !ResolveInfoRowByKey(table, actualKey, row) ||
                !row || row == kInvSlot_EmptyType || world != Player::GetControlledOwner())
                return probe;

            probe.actualKey = actualKey;
            probe.registered = true;
            probe.typeId = row;

            uintptr_t def = 0;
            uint32_t residentKey = 0;
            if (DefForRow(g_itemTableGlobal, row, &def) && Read32(def, &residentKey) && residentKey == actualKey)
                probe.cached = true;

            if (checkOwned)
                probe.owned = IsTypeIdOwned(row);
            return probe;
        }

        const uint16_t tid = FindTypeIdByKey(key);
        if (tid)
        {
            probe.typeId = tid;
            probe.registered = true;
            probe.cached = true;
            if (checkOwned) probe.owned = IsTypeIdOwned(tid);
        }
        return probe;
    }

    Inventory::LiveDlcRuntimeInfo Inventory::GetLiveDlcRuntimeInfo()
    {
        LiveDlcRuntimeInfo info{};
        EnsureTablesResolved();
        ResolveItemInfoLazyLoader();
        info.lazyLoaderReady = (oItemInfoGetOrLoadRow != nullptr);
        info.locMgrReady = (g_locMgrGlobal != 0);

        if (g_itemTableGlobal)
        {
            uintptr_t table = 0;
            InfoTableView view{};
            if (ReadPtr(g_itemTableGlobal, &table) && table >= kMinPointer &&
                ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014))
            {
                info.itemTableReady = true;
                info.itemTableRows = view.count;
                uint32_t cached = 0;
                for (uint32_t i = 0; i < view.count; ++i)
                    if (view.Row(i) >= kMinPointer) ++cached;
                info.itemTableCachedRows = cached;
            }
        }

        if (ModernInfo())
        {
            static bool s_gvSearched = false;
            if (!s_gvSearched)
            {
                s_gvSearched = true;
                g_gvTableGlobal = FindTableGlobal("GamePlayVariableInfo");
            }
            if (g_gvTableGlobal)
            {
                uintptr_t table = 0;
                InfoTableView view{};
                if (ReadPtr(g_gvTableGlobal, &table) && table >= kMinPointer &&
                    ReadInfoTable(table, view, true))
                {
                    info.gvTableReady = true;
                    info.gvTableRows = view.count;
                }
            }
        }
        return info;
    }

    uint16_t Inventory::FindTypeIdByKey(const char* key)
    {
        if (!key || !key[0]) return 0;
        if (ModernInfo())
        {
            const LiveItemProbe probe = ProbeLiveItemByKey(key, false);
            if (!probe.registered || !probe.typeId) return 0;
            return (probe.cached || probe.canLazyLoad) ? probe.typeId : 0;
        }
        BuildCatalog();
        for (const auto& g : g_catalog)
        {
            for (const auto& it : g.items)
            {
                if (_stricmp(it.key, key) == 0)
                    return it.typeId;
            }
        }
        // Fallback: direct table scan in case it had no name or was uncategorized
        if (g_itemTableGlobal)
        {
            uintptr_t table = 0;
            if (ReadPtr(g_itemTableGlobal, &table) && table >= kMinPointer)
            {
                InfoTableView view{};
                if (ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014) && view.count > 0 && view.count <= 65536)
                {
                    const uint32_t count = view.count;
                    char rowKey[64]{};
                    for (uint32_t row = 0; row < count; ++row)
                    {
                        const uint16_t tid = static_cast<uint16_t>(row);
                        if (tid == kInvSlot_EmptyType || tid == 0) continue;
                        if (KeyForType(tid, rowKey, sizeof(rowKey)))
                        {
                            if (_stricmp(rowKey, key) == 0)
                                return tid;
                        }
                    }
                }
            }
        }
        return 0;
    }

    bool Inventory::AddItemByKey(const char* key, int64_t count)
    {
        if (!key || count <= 0) return false;
        uint16_t tid = FindTypeIdByKey(key);
        if (!tid)
        {
            LOG_WARN("inventory: item '%s' not found in item table.", key);
            return false;
        }
        return AddItem(tid, count);
    }

    // Background thread scan for wallet money (WeMod / Heap Scanner from Trinity-1.2.1)
    static void BackgroundCurrencyScan(int64_t origCopper, int64_t copperAmount)
    {
        uintptr_t modBase = 0, modEnd = 0;
        __try {
            HMODULE hMod = GetModuleHandleA(nullptr);
            modBase = reinterpret_cast<uintptr_t>(hMod);
            auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(hMod);
            auto* nt  = reinterpret_cast<IMAGE_NT_HEADERS*>(
                reinterpret_cast<uint8_t*>(hMod) + dos->e_lfanew);
            modEnd = modBase + nt->OptionalHeader.SizeOfImage;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            modEnd = modBase + 0x10000000;
        }

        MEMORY_BASIC_INFORMATION mbi{};
        uintptr_t addr = 0x10000;
        while (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) > 0)
        {
            const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const size_t    size = mbi.RegionSize;

            const bool writable = (mbi.Protect == PAGE_READWRITE);
            const bool safe =
                mbi.State == MEM_COMMIT && size >= 8 && writable &&
                !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
                !(modEnd > modBase && base >= modBase && base < modEnd);

            if (safe)
            {
                // Heap Scanner disabled: Removed unsafe WeMod memory scanning that caused memory corruption.
            }

            addr = base + size;
            if (addr >= 0x7FFFFFFFFFFF || addr <= base) break;
        }
    }

    // 1. Direct Silver Setter (Sets exact silver balance in bag + server container)
    bool Inventory::SetDirectSilver(int64_t silverAmount)
    {
        if (!InventoryWritesAllowed()) return false;
        if (silverAmount < 0) silverAmount = 0;
        const int64_t copperAmount = silverAmount * 100;
        RefreshImpl(true);

        const uint16_t moneyTid = FindTypeIdByKey("Money_Copper");
        if (moneyTid == 0) return false;

        // ---- Capture original copper BEFORE any writes ----
        int64_t origCopper = 0;
        for (size_t s = 0; s < g_storages.size(); ++s)
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    const Item& it = g_storages[s].groups[g].items[i];
                    if (it.typeId == moneyTid || (moneyTid == 0 && _stricmp(it.key, "Money_Copper") == 0))
                    { origCopper = it.qty; goto origCaptured; }
                }
        origCaptured:;

        // Ensure max stack cap is unlocked for Money_Copper
        uintptr_t moneyDef = 0;
        if (DefForRow(g_itemTableGlobal, moneyTid, &moneyDef))
        {
            Write64(moneyDef + kOff_ItemDef_MaxStackCount, 999999999999ULL);
            Write8(moneyDef + ItemCapOffset(), 0);
        }

        bool written = false;

        // A. Write to existing Money_Copper slots in all holders
        auto writeHolderMoney = [&](uintptr_t holder) {
            if (!holder || holder < kMinPointer) return false;
            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || !Read32(holder + kOff_InvHolder_Count, &bcount)) return false;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return false;

            bool hWritten = false;
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;
                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || !Read16(bucket + kOff_InvBucket_Count, &scount)) continue;
                if (slots < kMinPointer || scount == 0 || scount > 8192) continue;

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid != moneyTid) continue;
                    Write64(slot + kOff_InvSlot_Quantity, copperAmount);
                    hWritten = true;
                }
            }
            return hWritten;
        };

        const uintptr_t clientH = CurrentHolder();
        const uintptr_t serverH = ServerHolder();
        if (writeHolderMoney(clientH)) written = true;
        if (writeHolderMoney(serverH)) written = true;

        for (int c = 0; c < 3; ++c)
        {
            const uintptr_t candChar = CharacterAddr(c);
            if (candChar >= kMinPointer)
            {
                uintptr_t h = HolderForContainer(candChar);
                if (h && writeHolderMoney(h)) written = true;

                uintptr_t sub = 0;
                if (ReadPtr(candChar + kOff_Container_Sub, &sub) && sub >= kMinPointer)
                {
                    uintptr_t subH = 0;
                    if (ReadPtr(sub + kOff_Sub_Holder, &subH) && subH >= kMinPointer)
                        if (writeHolderMoney(subH)) written = true;
                }

                uintptr_t compRoot = 0;
                if (ReadPtr(candChar + 0x68, &compRoot) && compRoot >= kMinPointer)
                {
                    uintptr_t actContainer = 0;
                    if (ReadPtr(compRoot + 0xB8, &actContainer) && actContainer >= kMinPointer)
                    {
                        uintptr_t actH = HolderForContainer(actContainer);
                        if (actH && writeHolderMoney(actH)) written = true;
                    }
                }
            }
        }

        Candidate snap[kMaxCandidates] = {};
        const int n = SnapshotCandidates(snap);
        for (int i = 0; i < n; ++i)
        {
            uintptr_t ch = snap[i].holder ? snap[i].holder : HolderForContainer(snap[i].container);
            if (ch && HolderLooksValid(ch))
            {
                if (writeHolderMoney(ch)) written = true;
            }
        }

        // Also update cached g_storages
        for (size_t s = 0; s < g_storages.size(); ++s)
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    Item& it = g_storages[s].groups[g].items[i];
                    if (it.typeId == moneyTid || (moneyTid == 0 && _stricmp(it.key, "Money_Copper") == 0))
                    {
                        if (Write64(it.slot + kOff_InvSlot_Quantity, copperAmount))
                        {
                            WriteServerMirror(it.bucketIdx, it.slotIdx, it.typeId, it.qty, copperAmount);
                            it.qty = copperAmount;
                            written = true;
                        }
                    }
                }

        // B. If player has no Money_Copper slot yet (brand new save or 0 coins):
        if (!written)
        {
            if (CommitAdd(moneyTid, copperAmount))
            {
                written = true;
            }
            else
            {
                AddItem(moneyTid, copperAmount);
                written = true;
            }
        }

        // The memory injection has been delegated to Wallet Native Hooks.
        // We just update the HUD value through the spoof so the engine saves it automatically upon any transaction.
        if (copperAmount == 0)
            g_walletSpoofValue = -1; // Disable spoof
        else
            g_walletSpoofValue = copperAmount; // Enable spoof

        written = true;

        ConsolidateMoney();
        RefreshImpl(true);
        LOG("inventory: SetDirectSilver -> %lld Silver (%lld Copper) [status=%d].", silverAmount, copperAmount, written ? 1 : 0);
        return written;
    }

    // 2. Direct Silver Adder (Adds silver amount to existing balance)
    bool Inventory::AddDirectSilver(int64_t silverAmount)
    {
        if (!InventoryWritesAllowed()) return false;
        if (silverAmount <= 0) return false;
        const int64_t copperAmount = silverAmount * 100;
        RefreshImpl(true);

        const uint16_t moneyTid = FindTypeIdByKey("Money_Copper");
        if (moneyTid == 0) return false;

        // Check current balance
        int64_t curCopper = 0;
        for (size_t s = 0; s < g_storages.size(); ++s)
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    const Item& it = g_storages[s].groups[g].items[i];
                    if (it.typeId == moneyTid || (moneyTid == 0 && _stricmp(it.key, "Money_Copper") == 0))
                    {
                        curCopper = it.qty;
                        break;
                    }
                }

        const int64_t targetSilver = (curCopper + copperAmount) / 100;
        return SetDirectSilver(targetSilver);
    }

    // 3. Spawns Full Silver Pouches (Silver_Pack)
    bool Inventory::SpawnSilverPouches(int64_t count)
    {
        if (!InventoryWritesAllowed()) return false;
        if (count <= 0) return false;
        uint16_t tid = FindTypeIdByKey("Silver_Pack");
        if (!tid)
        {
            LOG_WARN("inventory: Silver_Pack not found in item table.");
            return false;
        }
        return AddItem(tid, count);
    }

    // 4. Liquidates all Full Silver Pouches in bag directly into Silver Coins
    bool Inventory::CashInAllSilverPouches(int64_t* outSilverAdded)
    {
        if (!InventoryWritesAllowed()) return false;
        if (outSilverAdded) *outSilverAdded = 0;
        RefreshImpl(true);

        const uint16_t moneyTid = FindTypeIdByKey("Money_Copper");
        const uint16_t silverPackTid = FindTypeIdByKey("Silver_Pack");

        if (!silverPackTid) return false;

        int64_t addedCopper = 0;
        int pouchesCleared = 0;

        // 1. Scan and wipe from g_storages
        for (size_t s = 0; s < g_storages.size(); ++s)
        {
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
            {
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    Item& it = g_storages[s].groups[g].items[i];
                    if (it.qty > 0 && (it.typeId == silverPackTid || (it.key && _stricmp(it.key, "Silver_Pack") == 0)))
                    {
                        addedCopper += it.qty * 1000000LL; // 10,000 Silver per Full Silver Pouch
                        Write16(it.slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                        Write64(it.slot + kOff_InvSlot_Quantity, 0);
                        WriteServerMirror(it.bucketIdx, it.slotIdx, kInvSlot_EmptyType, it.qty, 0);
                        it.typeId = kInvSlot_EmptyType;
                        it.qty = 0;
                        ++pouchesCleared;
                    }
                }
            }
        }

        // 2. Scan and wipe from all holders
        auto cleanHolderPouches = [&](uintptr_t holder) {
            if (!holder || holder < kMinPointer) return;
            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || !Read32(holder + kOff_InvHolder_Count, &bcount)) return;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return;

            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;
                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || !Read16(bucket + kOff_InvBucket_Count, &scount)) continue;
                if (slots < kMinPointer || scount == 0 || scount > 8192) continue;

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid != silverPackTid) continue;
                    Write16(slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                    Write64(slot + kOff_InvSlot_Quantity, 0);
                    WriteServerMirror(b, i, kInvSlot_EmptyType, 0, 0);
                }
            }
            RepairUsedSlots(holder);
        };

        cleanHolderPouches(CurrentHolder());
        cleanHolderPouches(ServerHolder());

        Candidate snap[kMaxCandidates] = {};
        const int n = SnapshotCandidates(snap);
        for (int i = 0; i < n; ++i)
        {
            uintptr_t ch = snap[i].holder ? snap[i].holder : HolderForContainer(snap[i].container);
            if (ch && HolderLooksValid(ch)) cleanHolderPouches(ch);
        }

        if (addedCopper <= 0)
        {
            LOG_WARN("inventory: no Full Silver Pouches found to cash in.");
            return false;
        }

        const int64_t silverToAdd = addedCopper / 100;
        AddDirectSilver(silverToAdd);

        if (outSilverAdded) *outSilverAdded = silverToAdd;
        LOG("inventory: Cashed in %d Full Silver Pouches for +%lld Silver.", pouchesCleared, silverToAdd);
        return true;
    }

    // 5. Adds Camp Provisions & Supplies (Camp Money, Food, Weaponry)
    bool Inventory::AddCampCurrency(int64_t amount)
    {
        if (!InventoryWritesAllowed()) return false;
        if (amount <= 0) return false;
        
        // Instead of AddItem which fails to update the Camp Container, we boost the getter!
        g_campSpoofAddedValue += amount;
        
        // Let's also do AddItem just in case the game needs it for something else
        for (const char* campKey : { "Money_Camp_Money", "Money_Camp_Food", "Money_Camp_Weapon", "Money_Camp_Wood", "Money_Camp_Stone" })
        {
            uint16_t tid = FindTypeIdByKey(campKey);
            if (tid)
            {
                AddItem(tid, amount);
            }
        }
        RefreshImpl(true);
        return true;
    }

    int Inventory::ConsolidateMoney()
    {
        if (!InventoryWritesAllowed()) return 0;
        RefreshImpl(true);
        const uint16_t moneyTid = FindTypeIdByKey("Money_Copper");

        // Ensure max stack for Money_Copper in item table is set to 999,999,999,999 so it never splits into 1000.00 slots
        uintptr_t moneyDef = 0;
        if (moneyTid != 0 && DefForRow(g_itemTableGlobal, moneyTid, &moneyDef))
        {
            Write64(moneyDef + kOff_ItemDef_MaxStackCount, 999999999999ULL);
        }

        int64_t totalCopper = 0;
        int duplicateSlotsFound = 0;
        uintptr_t firstSlot = 0;
        uint16_t firstBucket = 0;
        uint16_t firstSlotIdx = 0;

        for (size_t s = 0; s < g_storages.size(); ++s)
        {
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
            {
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    Item& it = g_storages[s].groups[g].items[i];
                    if (it.typeId == moneyTid || (moneyTid == 0 && _stricmp(it.key, "Money_Copper") == 0))
                    {
                        if (firstSlot == 0)
                        {
                            firstSlot = it.slot;
                            firstBucket = it.bucketIdx;
                            firstSlotIdx = it.slotIdx;
                            totalCopper += it.qty;
                        }
                        else
                        {
                            // Merge and clear duplicate money slot
                            totalCopper += it.qty;
                            Write16(it.slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                            Write64(it.slot + kOff_InvSlot_Quantity, 0);
                            WriteServerMirror(it.bucketIdx, it.slotIdx, kInvSlot_EmptyType, it.qty, 0);
                            it.typeId = kInvSlot_EmptyType;
                            it.qty = 0;
                            ++duplicateSlotsFound;
                        }
                    }
                }
            }
        }

        auto cleanHolderDuplicates = [&](uintptr_t holder, int64_t targetCopper) {
            if (!holder || holder < kMinPointer) return;
            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || !Read32(holder + kOff_InvHolder_Count, &bcount))
                return;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return;

            uintptr_t holderFirstSlot = 0;
            int64_t holderCopper = 0;

            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bptr = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bptr)) break;
                if (bptr < kMinPointer) continue;
                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bptr + kOff_InvBucket_Slots, &slots) || !Read16(bptr + kOff_InvBucket_Count, &scount)) continue;
                if (slots < kMinPointer || scount == 0 || scount > 8192) continue;

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t s = slots + static_cast<uintptr_t>(i) * core::GetSlotStride();
                    uint16_t tid = 0;
                    if (!Read16(s + kOff_InvSlot_TypeId, &tid) || tid == kInvSlot_EmptyType || tid == 0) continue;
                    char key[64] = "";
                    KeyForType(tid, key, sizeof(key));
                    if (tid == moneyTid || (moneyTid == 0 && _stricmp(key, "Money_Copper") == 0) || _stricmp(key, "Money_Copper") == 0)
                    {
                        if (holderFirstSlot == 0)
                        {
                            holderFirstSlot = s;
                            int64_t q = 0;
                            Read64(s + kOff_InvSlot_Quantity, &q);
                            holderCopper += q;
                        }
                        else
                        {
                            // Clear duplicate slot within THIS holder
                            int64_t q = 0;
                            Read64(s + kOff_InvSlot_Quantity, &q);
                            holderCopper += q;
                            Write16(s + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                            Write64(s + kOff_InvSlot_Quantity, 0);
                            ++duplicateSlotsFound;
                        }
                    }
                }
            }
            if (holderFirstSlot != 0)
            {
                const int64_t finalQty = (targetCopper > 0) ? targetCopper : holderCopper;
                Write64(holderFirstSlot + kOff_InvSlot_Quantity, finalQty);
            }
        };

        const int64_t targetTotal = (totalCopper > 0) ? totalCopper : 0;
        cleanHolderDuplicates(CurrentHolder(), targetTotal);
        cleanHolderDuplicates(ServerHolder(), targetTotal);

        Candidate snap[kMaxCandidates] = {};
        const int n = SnapshotCandidates(snap);
        for (int i = 0; i < n; ++i)
        {
            uintptr_t ch = snap[i].holder ? snap[i].holder : HolderForContainer(snap[i].container);
            if (ch && HolderLooksValid(ch))
            {
                cleanHolderDuplicates(ch, targetTotal);
            }
        }

        if (firstSlot != 0 && totalCopper > 0)
        {
            Write64(firstSlot + kOff_InvSlot_Quantity, totalCopper);
            WriteServerMirror(firstBucket, firstSlotIdx, moneyTid, totalCopper, totalCopper);
        }

        RepairUsedSlots(CurrentHolder());
        RepairUsedSlots(ServerHolder());
        RefreshImpl(true);
        return duplicateSlotsFound;
    }

    int Inventory::ConsolidateAllItems()
    {
        if (!InventoryWritesAllowed()) return 0;
        int moneyCleaned = ConsolidateMoney();
        RefreshImpl(true);
        int duplicateSlotsFound = moneyCleaned;

        // Group items by typeId in each storage bucket
        for (size_t s = 0; s < g_storages.size(); ++s)
        {
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
            {
                std::unordered_map<uint16_t, size_t> firstItemIndex;
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    Item& it = g_storages[s].groups[g].items[i];
                    if (it.typeId == kInvSlot_EmptyType || it.typeId == 0 || it.qty <= 0) continue;
                    if (!IsTypeStackable(it.typeId)) continue;

                    auto itFirst = firstItemIndex.find(it.typeId);
                    if (itFirst == firstItemIndex.end())
                    {
                        firstItemIndex[it.typeId] = i;
                    }
                    else
                    {
                        // Duplicate found! Merge into first item
                        Item& master = g_storages[s].groups[g].items[itFirst->second];
                        master.qty += it.qty;
                        Write64(master.slot + kOff_InvSlot_Quantity, master.qty);
                        WriteServerMirror(master.bucketIdx, master.slotIdx, master.typeId, 0, master.qty);

                        // Clear duplicate slot
                        Write16(it.slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                        Write64(it.slot + kOff_InvSlot_Quantity, 0);
                        WriteServerMirror(it.bucketIdx, it.slotIdx, kInvSlot_EmptyType, it.qty, 0);
                        it.typeId = kInvSlot_EmptyType;
                        it.qty = 0;
                        ++duplicateSlotsFound;
                    }
                }
            }
        }

        // Also sweep through all buckets in client and server holders directly
        auto cleanHolderDuplicates = [&](uintptr_t holder) {
            if (!holder || holder < kMinPointer) return;
            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || !Read32(holder + kOff_InvHolder_Count, &bcount))
                return;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return;

            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bptr = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bptr)) break;
                if (bptr < kMinPointer) continue;
                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bptr + kOff_InvBucket_Slots, &slots) || !Read16(bptr + kOff_InvBucket_Count, &scount)) continue;
                if (slots < kMinPointer || scount == 0 || scount > 8192) continue;

                std::unordered_map<uint16_t, uintptr_t> firstSlotMap;
                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slotAddr = slots + static_cast<uintptr_t>(i) * core::GetSlotStride();
                    uint16_t tid = 0;
                    if (!Read16(slotAddr + kOff_InvSlot_TypeId, &tid) || tid == kInvSlot_EmptyType || tid == 0) continue;
                    if (!IsTypeStackable(tid)) continue;

                    auto itSlot = firstSlotMap.find(tid);
                    if (itSlot == firstSlotMap.end())
                    {
                        firstSlotMap[tid] = slotAddr;
                    }
                    else
                    {
                        int64_t qMaster = 0, qDup = 0;
                        Read64(itSlot->second + kOff_InvSlot_Quantity, &qMaster);
                        Read64(slotAddr + kOff_InvSlot_Quantity, &qDup);
                        qMaster += qDup;
                        Write64(itSlot->second + kOff_InvSlot_Quantity, qMaster);

                        Write16(slotAddr + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                        Write64(slotAddr + kOff_InvSlot_Quantity, 0);
                        ++duplicateSlotsFound;
                    }
                }
            }
        };

        cleanHolderDuplicates(CurrentHolder());
        cleanHolderDuplicates(ServerHolder());

        return duplicateSlotsFound;
    }

    bool Inventory::AddItem(uint16_t typeId, int64_t qty)
    {
        if (!InventoryWritesAllowed()) return false;
        if (qty < 1) return false;
        if (typeId == kInvSlot_EmptyType || typeId == 0) return false;
        uintptr_t def = 0;
        if (!DefForRow(g_itemTableGlobal, typeId, &def) && !ValidModernItemRow(typeId)) return false; // unknown item
        {
            std::lock_guard<std::mutex> lk(g_singleAddMutex);
            g_singleAddQueue.push_back({ typeId, qty });
        }
        g_addState.store(static_cast<int>(AddState::Pending), std::memory_order_release);
        return true;
    }

    Inventory::AddState Inventory::AddStatus()
    {
        return static_cast<AddState>(g_addState.load(std::memory_order_acquire));
    }

    bool Inventory::AddItemsBulk(const uint16_t* typeIds, int count, int64_t qtyEach)
    {
        if (!InventoryWritesAllowed()) return false;
        if (!typeIds || count <= 0 || qtyEach < 1) return false;
        if (g_bulkActive.load(std::memory_order_acquire)) return false; // one bulk at a time

        // Filter to known items up front, on this (render) thread, so the game
        // thread only ever pops requests it can act on and the total it reports
        // is the count it will actually attempt.
        std::vector<AddRequest> batch;
        batch.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i)
        {
            const uint16_t tid = typeIds[i];
            if (tid == kInvSlot_EmptyType || tid == 0) continue;
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, tid, &def) && !ValidModernItemRow(tid)) continue; // unknown item
            batch.push_back({ tid, qtyEach });
        }
        if (batch.empty()) return false;

        const int queued = static_cast<int>(batch.size());
        {
            std::lock_guard<std::mutex> lk(g_bulkMutex);
            g_bulkQueue = std::move(batch);
        }
        g_bulkAdded.store(0, std::memory_order_relaxed);
        g_bulkFailed.store(0, std::memory_order_relaxed);
        g_bulkTotal.store(queued, std::memory_order_release);
        g_bulkActive.store(true, std::memory_order_release); // release last: publishes the queue
        return true;
    }

    Inventory::BulkAdd Inventory::BulkAddStatus()
    {
        BulkAdd s{};
        s.total  = g_bulkTotal.load(std::memory_order_acquire);
        s.added  = g_bulkAdded.load(std::memory_order_acquire);
        s.failed = g_bulkFailed.load(std::memory_order_acquire);
        s.active = g_bulkActive.load(std::memory_order_acquire);
        return s;
    }

    bool Inventory::RemoveItem(int st, int cat, int idx)
    {
        if (!InventoryWritesAllowed()) return false;
        Item* ip = ItemAt(st, cat, idx);
        if (!ip) return false;
        Item& it = *ip;

        // Record into Lost & Sold items tracker
        RecordLostItem(it.typeId, it.qty, it.name, it.key, it.icon, "Deleted via Menu");

        const uintptr_t stride = SlotStride();

        // Fully zero out the client slot except setting typeId to EmptyType (0xFFFF)
        if (it.slot >= kMinPointer)
        {
            memset(reinterpret_cast<void*>(it.slot), 0, stride);
            Write16(it.slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
        }

        // ...and the mirrored server slot, or the reconcile restores the item.
        const uintptr_t sh = ServerHolder();
        if (sh)
        {
            uintptr_t sSlot = SlotByPos(sh, it.bucketIdx, it.slotIdx, it.typeId);
            if (sSlot >= kMinPointer)
            {
                memset(reinterpret_cast<void*>(sSlot), 0, stride);
                Write16(sSlot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
            }
        }

        // Repair bucket occupancy counters
        RepairUsedSlots(CurrentHolder());
        if (sh) RepairUsedSlots(sh);

        it.qty    = 0;
        it.typeId = kInvSlot_EmptyType; // reflect immediately until next Refresh
        return true;
    }

    namespace
    {
        std::mutex g_lostMutex;
        std::vector<Inventory::LostItemRecord> g_lostHistory;
        bool g_lostLoaded = false;

        std::string GetLostFilePath()
        {
            HMODULE mod = nullptr;
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(&Inventory::Install), &mod);
            char path[MAX_PATH]{};
            if (mod && GetModuleFileNameA(mod, path, MAX_PATH))
            {
                char* slash = strrchr(path, '\\');
                if (slash)
                {
                    strcpy_s(slash + 1, static_cast<size_t>(path + MAX_PATH - slash - 1), "Trinity_LostItems.txt");
                    return std::string(path);
                }
            }
            return "Trinity_LostItems.txt";
        }
    }

    void Inventory::SaveLostItems()
    {
        std::lock_guard<std::mutex> lk(g_lostMutex);
        const std::string path = GetLostFilePath();
        FILE* fp = _fsopen(path.c_str(), "w", _SH_DENYNO);
        if (!fp) return;

        for (const auto& rec : g_lostHistory)
        {
            fprintf(fp, "%u|%lld|%s|%s|%s|%s|%s\n",
                    rec.typeId, static_cast<long long>(rec.qty),
                    rec.name[0] ? rec.name : "Unknown",
                    rec.key[0] ? rec.key : "none",
                    rec.icon[0] ? rec.icon : "none",
                    rec.source[0] ? rec.source : "Lost",
                    rec.timeStr[0] ? rec.timeStr : "");
        }
        fclose(fp);
    }

    void Inventory::LoadLostItems()
    {
        std::lock_guard<std::mutex> lk(g_lostMutex);
        if (g_lostLoaded) return;
        g_lostLoaded = true;
        g_lostHistory.clear();

        const std::string path = GetLostFilePath();
        FILE* fp = _fsopen(path.c_str(), "r", _SH_DENYNO);
        if (!fp) return;

        char line[512];
        while (fgets(line, sizeof(line), fp))
        {
            char* nl = strpbrk(line, "\r\n");
            if (nl) *nl = 0;
            if (!line[0]) continue;

            LostItemRecord rec{};
            uint32_t tid = 0;
            long long qty = 0;
            char name[64]{}, key[64]{}, icon[96]{}, source[48]{}, timeStr[32]{};

            char* next = nullptr;
            char* token = strtok_s(line, "|", &next);
            if (token) tid = static_cast<uint32_t>(atoi(token));
            token = strtok_s(nullptr, "|", &next);
            if (token) qty = _atoi64(token);
            token = strtok_s(nullptr, "|", &next);
            if (token) snprintf(name, sizeof(name), "%s", token);
            token = strtok_s(nullptr, "|", &next);
            if (token) snprintf(key, sizeof(key), "%s", token);
            token = strtok_s(nullptr, "|", &next);
            if (token) snprintf(icon, sizeof(icon), "%s", token);
            token = strtok_s(nullptr, "|", &next);
            if (token) snprintf(source, sizeof(source), "%s", token);
            token = strtok_s(nullptr, "|", &next);
            if (token) snprintf(timeStr, sizeof(timeStr), "%s", token);

            if (tid > 0 && qty > 0)
            {
                rec.typeId = static_cast<uint16_t>(tid);
                rec.qty    = qty;
                strcpy_s(rec.name, name);
                strcpy_s(rec.key, strcmp(key, "none") != 0 ? key : "");
                strcpy_s(rec.icon, strcmp(icon, "none") != 0 ? icon : "");
                strcpy_s(rec.source, source);
                strcpy_s(rec.timeStr, timeStr);
                g_lostHistory.push_back(rec);
            }
        }
        fclose(fp);
    }

    void Inventory::RecordLostItem(uint16_t typeId, int64_t qty, const char* name, const char* key, const char* icon, const char* source)
    {
        if (typeId == kInvSlot_EmptyType || typeId == 0 || qty <= 0) return;
        LoadLostItems();

        SYSTEMTIME st;
        GetLocalTime(&st);
        char timeBuf[32];
        snprintf(timeBuf, sizeof(timeBuf), "%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);

        {
            std::lock_guard<std::mutex> lk(g_lostMutex);
            const char* src = (source && source[0]) ? source : "Sold / Discarded";

            // If same item & source already in top entries, accumulate quantity
            for (auto& existing : g_lostHistory)
            {
                if (existing.typeId == typeId && strcmp(existing.source, src) == 0)
                {
                    existing.qty += qty;
                    snprintf(existing.timeStr, sizeof(existing.timeStr), "%s", timeBuf);
                    goto done_record;
                }
            }

            LostItemRecord rec{};
            rec.typeId = typeId;
            rec.qty    = qty;
            if (name && name[0]) snprintf(rec.name, sizeof(rec.name), "%s", name);
            else snprintf(rec.name, sizeof(rec.name), "Item #%u", typeId);
            if (key && key[0]) snprintf(rec.key, sizeof(rec.key), "%s", key);
            if (icon && icon[0]) snprintf(rec.icon, sizeof(rec.icon), "%s", icon);
            snprintf(rec.source, sizeof(rec.source), "%s", src);
            snprintf(rec.timeStr, sizeof(rec.timeStr), "%s", timeBuf);

            g_lostHistory.insert(g_lostHistory.begin(), rec);
            if (g_lostHistory.size() > 100)
                g_lostHistory.pop_back();
        }

    done_record:
        SaveLostItems();
    }

    int Inventory::GetLostItemsCount()
    {
        LoadLostItems();
        std::lock_guard<std::mutex> lk(g_lostMutex);
        return static_cast<int>(g_lostHistory.size());
    }

    bool Inventory::GetLostItem(int index, LostItemRecord* out)
    {
        if (!out) return false;
        LoadLostItems();
        std::lock_guard<std::mutex> lk(g_lostMutex);
        if (index < 0 || index >= static_cast<int>(g_lostHistory.size())) return false;
        *out = g_lostHistory[index];

        // Self-heal corrupted or truncated icons/names from live item definitions
        if (out->typeId > 0)
        {
            char liveIcon[96]{};
            if (IconForType(out->typeId, liveIcon, sizeof(liveIcon)) && liveIcon[0])
            {
                strcpy_s(out->icon, liveIcon);
                strcpy_s(g_lostHistory[index].icon, liveIcon);
            }
        }
        else if (out->key[0])
        {
            uint16_t tid = FindTypeIdByKey(out->key);
            if (tid > 0)
            {
                out->typeId = tid;
                g_lostHistory[index].typeId = tid;
                char liveIcon[96]{};
                if (IconForType(tid, liveIcon, sizeof(liveIcon)) && liveIcon[0])
                {
                    strcpy_s(out->icon, liveIcon);
                    strcpy_s(g_lostHistory[index].icon, liveIcon);
                }
            }
        }
        return true;
    }

    bool Inventory::RestoreLostItem(int index)
    {
        if (!InventoryWritesAllowed()) return false;
        LoadLostItems();
        LostItemRecord rec{};
        {
            std::lock_guard<std::mutex> lk(g_lostMutex);
            if (index < 0 || index >= static_cast<int>(g_lostHistory.size())) return false;
            rec = g_lostHistory[index];
            g_lostHistory.erase(g_lostHistory.begin() + index);
        }
        SaveLostItems();
        return AddItem(rec.typeId, rec.qty);
    }

    int Inventory::RestoreAllLostItems()
    {
        if (!InventoryWritesAllowed()) return 0;
        LoadLostItems();
        std::vector<uint16_t> batchTypes;
        {
            std::lock_guard<std::mutex> lk(g_lostMutex);
            for (const auto& rec : g_lostHistory)
            {
                for (int64_t q = 0; q < rec.qty && q < 999; ++q)
                    batchTypes.push_back(rec.typeId);
            }
            g_lostHistory.clear();
        }
        SaveLostItems();

        if (batchTypes.empty()) return 0;
        if (AddItemsBulk(batchTypes.data(), static_cast<int>(batchTypes.size()), 1))
            return static_cast<int>(batchTypes.size());

        return 0;
    }

    void Inventory::ClearLostItems()
    {
        {
            std::lock_guard<std::mutex> lk(g_lostMutex);
            g_lostHistory.clear();
        }
        SaveLostItems();
    }

    int  Inventory::GetRecentlyRemovedCount()                       { return GetLostItemsCount(); }
    bool Inventory::GetRecentlyRemovedItem(int i, RemovedItemRecord* o) { return GetLostItem(i, o); }
    bool Inventory::RestoreRecentlyRemoved(int i)                   { return RestoreLostItem(i); }
    void Inventory::ClearRecentlyRemoved()                          { ClearLostItems(); }

    bool Inventory::IsTypeIdOwned(uint16_t typeId)
    {
        if (!Player::Ready() || typeId == 0 || typeId == kInvSlot_EmptyType) return false;
        if (g_storages.empty())
            RefreshImpl(false);

        for (const auto& store : g_storages)
        {
            for (const auto& group : store.groups)
            {
                for (const auto& it : group.items)
                {
                    if (it.typeId == typeId && it.qty > 0)
                        return true;
                }
            }
        }
        return false;
    }

    bool Inventory::IsItemKeyOwned(const char* key)
    {
        if (!Player::Ready() || !key || !key[0]) return false;
        if (g_storages.empty())
            RefreshImpl(false);

        for (const auto& store : g_storages)
        {
            for (const auto& group : store.groups)
            {
                for (const auto& it : group.items)
                {
                    if (it.key && _stricmp(it.key, key) == 0 && it.qty > 0)
                        return true;
                }
            }
        }
        return false;
    }

    int Inventory::RestoreCategoryMissing(const char* const* itemKeys, int count)
    {
        if (!InventoryWritesAllowed()) return 0;
        if (!Player::Ready() || !itemKeys || count <= 0) return 0;
        RefreshImpl(false);

        std::vector<uint16_t> batch;
        for (int i = 0; i < count; ++i)
        {
            const char* k = itemKeys[i];
            if (!k || !k[0]) continue;
            if (!IsItemKeyOwned(k))
            {
                uint16_t tid = FindTypeIdByKey(k);
                if (tid && tid != kInvSlot_EmptyType)
                {
                    batch.push_back(tid);
                }
            }
        }

        if (batch.empty()) return 0;

        if (AddItemsBulk(batch.data(), static_cast<int>(batch.size()), 1))
            return static_cast<int>(batch.size());

        return 0;
    }

    Inventory::SealedArtifactStatus Inventory::GetSealedArtifactStatus()
    {
        if (!Player::Ready()) return SealedArtifactStatus{};
        RefreshImpl(false);
        SealedArtifactStatus status{};
        status.totalMax = 150;

        for (const auto& store : g_storages)
        {
            for (const auto& group : store.groups)
            {
                for (const auto& it : group.items)
                {
                    if (it.key && _strnicmp(it.key, "Sealed_Abyss_Artifact_", 22) == 0)
                    {
                        int num = atoi(it.key + 22);
                        if (num >= 1 && num <= 150)
                        {
                            if (!status.owned[num])
                            {
                                status.owned[num] = true;
                                status.totalUniqueOwned++;
                            }
                        }
                    }
                }
            }
        }
        return status;
    }

    int Inventory::AddMissingSealedArtifacts(int targetTotal)
    {
        if (!InventoryWritesAllowed()) return 0;
        if (targetTotal < 1) targetTotal = 1;
        if (targetTotal > 150) targetTotal = 150;

        SealedArtifactStatus status = GetSealedArtifactStatus();
        std::vector<uint16_t> batch;

        for (int num = 1; num <= 150 && (status.totalUniqueOwned + static_cast<int>(batch.size())) < targetTotal; ++num)
        {
            if (!status.owned[num])
            {
                char key[64];
                snprintf(key, sizeof(key), "Sealed_Abyss_Artifact_%04d", num);
                uint16_t tid = FindTypeIdByKey(key);
                if (tid && tid != kInvSlot_EmptyType)
                {
                    batch.push_back(tid);
                    status.owned[num] = true;
                }
            }
        }

        if (batch.empty()) return 0;

        if (AddItemsBulk(batch.data(), static_cast<int>(batch.size()), 1))
            return static_cast<int>(batch.size());

        return 0;
    }

    int Inventory::CleanDuplicateSealedArtifacts()
    {
        if (!InventoryWritesAllowed()) return 0;
        RefreshImpl(true);
        bool seen[151]{};
        int removed = 0;

        for (int s = 0; s < static_cast<int>(g_storages.size()); ++s)
        {
            for (int g = 0; g < static_cast<int>(g_storages[s].groups.size()); ++g)
            {
                for (int i = static_cast<int>(g_storages[s].groups[g].items.size()) - 1; i >= 0; --i)
                {
                    const auto& it = g_storages[s].groups[g].items[i];
                    if (it.key && _strnicmp(it.key, "Sealed_Abyss_Artifact_", 22) == 0)
                    {
                        int num = atoi(it.key + 22);
                        if (num >= 1 && num <= 150)
                        {
                            if (seen[num])
                            {
                                if (RemoveItem(s, g, i))
                                    ++removed;
                            }
                            else
                            {
                                seen[num] = true;
                            }
                        }
                    }
                }
            }
        }
        if (removed > 0)
            ForceRefresh();
        return removed;
    }

    uintptr_t Inventory::ClientHolderAddr()
    {
        return CurrentHolder();
    }

    uintptr_t Inventory::ServerHolderAddr()
    {
        return ServerHolder();
    }

    uint64_t Inventory::MutationEpoch() { return g_inventoryMutation.load(std::memory_order_acquire); }
    uintptr_t Inventory::ItemStride() { return SlotStride(); }

    uintptr_t Inventory::FindSlotByInstance(uintptr_t holder, int64_t targetInstId)
    {
        return FindSlotByInstanceHelper(holder, targetInstId);
    }

    static void ApplyInventorySlotInRealm(uintptr_t slot, Inventory::SlotApplyFn fn, void* userData, uint8_t realm)
    {
        Inventory::RealmState previous{};
        if (!Inventory::SwitchRealm(realm, previous)) return;
        __try { fn(slot, userData); }
        __finally { Inventory::RestoreRealm(previous); }
    }

    int Inventory::FindAndApplyAllHolders(int64_t targetInstId, SlotApplyFn fn, void* userData, uint16_t targetTypeId)
    {
        // A type match cannot authorize overwriting every copy of an item.
        // Equipped companion data is synchronized via native components instead.
        if (targetInstId <= 0 || !fn || IsTransactionActive()) return 0;

        uintptr_t visitedHolders[128] = {};
        int visitedCount = 0;

        auto applyHolder = [&](uintptr_t h, uint8_t realm) -> int {
            if (h < kMinPointer || !HolderLooksValid(h)) return 0;
            for (int v = 0; v < visitedCount; ++v)
                if (visitedHolders[v] == h) return 0;
            if (visitedCount < 128) visitedHolders[visitedCount++] = h;

            int matchedInHolder = 0;
            __try
            {
                uintptr_t buckets = 0;
                uint32_t  bcount  = 0;
                if (!ReadPtr(h + kOff_InvHolder_Buckets, &buckets)) return 0;
                if (!Read32(h + kOff_InvHolder_Count, &bcount) || bcount > 4096) return 0;

                const uintptr_t stride = SlotStride();
                for (uint32_t b = 0; b < bcount; ++b)
                {
                    uintptr_t bucket = 0;
                    if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                    if (bucket < kMinPointer) continue;

                    uintptr_t slots = 0;
                    uint16_t  scount = 0;
                    if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                    if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

                    for (uint16_t i = 0; i < scount; ++i)
                    {
                        const uintptr_t slot = slots + static_cast<uintptr_t>(i) * stride;
                        uint16_t tid = 0;
                        if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                        int64_t inst = 0;
                        Read64(slot + kOff_ItemVal_InstanceId, &inst);
                        const bool isMatch = inst == targetInstId &&
                                             (targetTypeId == 0 || tid == targetTypeId);
                        if (isMatch)
                        {
                            ApplyInventorySlotInRealm(slot, fn, userData, realm);
                            matchedInHolder++;
                        }
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
            return matchedInHolder;
        };

        int matched = 0;
        __try
        {
            // 1. Current Client Holder & Server Holder
            matched += applyHolder(CurrentHolder(), 0);
            matched += applyHolder(ServerHolder(), 1);

            // Never scan arbitrary subcomponent fields or historical captures
            // for write targets: pointer-bearing engine arrays can look like slots.
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}

        return matched;
    }

    int Inventory::SnapshotCandidateHolders(CandidateHolder* out, int maxCount)
    {
        if (!out || maxCount <= 0) return 0;
        Candidate snap[kMaxCandidates] = {};
        const int n = SnapshotCandidates(snap);
        const int toCopy = (n < maxCount) ? n : maxCount;
        for (int i = 0; i < toCopy; ++i)
        {
            out[i].container = snap[i].container;
            out[i].holder    = snap[i].holder;
        }
        return toCopy;
    }

    bool Inventory::SetNoBounty(bool enable)
    {
        if (!InventoryWritesAllowed()) return false;
        if (core::GetGameVersion().revision == 4014 || core::GetGameVersion().revision == 4090) return TickBounty4014(enable);
        // Gating safety: Do NOT modify table definitions during startup / main menu.
        // Wait until player is loaded into world so entity combat flags are not corrupted.
        if (!Player::Ready() && enable)
        {
            return false;
        }

        static int s_activeState = -1;
        const int targetState = enable ? 1 : 0;
        if (s_activeState == targetState) return true;

        EnsureTablesResolved();

        // 1. WantedInfo Table: Zero increase price on crimes
        static uintptr_t s_wantedGlobal = 0;
        static bool      s_wantedLooked = false;
        if (!s_wantedLooked)
        {
            s_wantedLooked = true;
            s_wantedGlobal = FindTableGlobal(kStr_WantedInfoTable);
            LOG(s_wantedGlobal ? "world: WantedInfo table @ %p - No Bounty available."
                               : "world: WantedInfo table not found - bounty price left alone.",
                reinterpret_cast<void*>(s_wantedGlobal));
        }

        int changed = 0;
        uint32_t wantedCount = 0;
        if (s_wantedGlobal)
        {
            uintptr_t table = 0;
            if (ReadPtr(s_wantedGlobal, &table) && table >= kMinPointer)
            {
                InfoTableView view{};
                if (ReadInfoTable(table, view, core::GetGameVersion().revision >= 4014) && (wantedCount = view.count) > 0 && wantedCount <= kWantedRows_Max)
                {
                    static std::vector<int64_t> s_origPrice;
                    static std::vector<char>    s_wantedCaptured;
                    if (s_wantedCaptured.size() != wantedCount)
                    {
                        s_origPrice.assign(wantedCount, 0);
                        s_wantedCaptured.assign(wantedCount, 0);
                    }

                    for (uint32_t row = 0; row < wantedCount; ++row)
                    {
                        uintptr_t def = 0;
                        if (!DefForRow(s_wantedGlobal, static_cast<uint16_t>(row), &def) || def < kMinPointer) continue;

                        if (enable)
                        {
                            if (!s_wantedCaptured[row])
                            {
                                int64_t orig = 0;
                                if (!Read64(def + kOff_WantedDef_IncreasePrice, &orig)) continue;
                                s_origPrice[row] = orig;
                                s_wantedCaptured[row] = 1;
                            }
                            if (Write64(def + kOff_WantedDef_IncreasePrice, 0)) ++changed;
                        }
                        else if (s_wantedCaptured[row])
                        {
                            if (Write64(def + kOff_WantedDef_IncreasePrice, static_cast<uint64_t>(s_origPrice[row])))
                                ++changed;
                        }
                    }
                }
            }
        }

        if (changed > 0)
        {
            s_activeState = targetState;
            LOG_OK("world: legacy No Bounty %s - changed %d/%u wanted definition(s).",
                   enable ? "applied" : "reverted", changed, wantedCount);
            return true;
        }
        return false;
    }

    uintptr_t Inventory::FindTableGlobal(const char* name, bool indirect)
    {
        return ::trinity::game::FindTableGlobal(name, indirect);
    }

    bool Inventory::UnlockAllBagSockets(int maxSock, int* modifiedCount)
    {
        if (!InventoryWritesAllowed()) return false;
        if (modifiedCount) *modifiedCount = 0;
        if (maxSock < 0 || maxSock > kSocket_Max || !Player::Ready() || IsTransactionActive()) return false;
        int count = 0;

        // Match Equipment's explicit socket layout; never probe alternate fields.
        const uintptr_t socketOffset = core::GetGameVersion().revision >= 2625
            ? kOff_ItemVal_SocketData : core::GetItemValSocketOffset();

        uintptr_t visitedHolders[2] = {};
        int visitedCount = 0;

        auto processHolder = [&](uintptr_t h, bool server) {
            if (maxSock == 0 || !Player::Ready() || IsTransactionActive()) return;
            if (h < kMinPointer || !HolderLooksValid(h)) return;
            for (int v = 0; v < visitedCount; ++v)
                if (visitedHolders[v] == h) return;
            visitedHolders[visitedCount++] = h;

            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(h + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return;
            if (!Read32(h + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return;

            const uintptr_t stride = SlotStride();
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

                auto sourceStillCurrent = [&]() {
                    uintptr_t liveBuckets = 0, liveBucket = 0, liveSlots = 0;
                    uint32_t liveBcount = 0;
                    uint16_t liveScount = 0;
                    return Player::Ready() && !IsTransactionActive() &&
                        (server ? ServerHolder() : CurrentHolder()) == h && SlotStride() == stride &&
                        ReadPtr(h + kOff_InvHolder_Buckets, &liveBuckets) && liveBuckets == buckets &&
                        Read32(h + kOff_InvHolder_Count, &liveBcount) && liveBcount == bcount &&
                        ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &liveBucket) && liveBucket == bucket &&
                        ReadPtr(bucket + kOff_InvBucket_Slots, &liveSlots) && liveSlots == slots &&
                        Read16(bucket + kOff_InvBucket_Count, &liveScount) && liveScount == scount;
                };

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * stride;
                    uint16_t tid = 0;
                    int64_t qty = 0, inst = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &qty) || qty <= 0) continue;
                    if (!Read64(slot + kOff_ItemVal_InstanceId, &inst) || inst <= 0) continue;

                    char key[64] = {};
                    char name[64] = {};
                    if (!KeyForType(tid, key, sizeof(key)) || !key[0]) continue;
                    DisplayNameForType(tid, name, sizeof(name));
                    const char* cat = DeduceCategoryFromItem(key, name);
                    if (!cat || !cat[0]) continue;

                    if (strstr(cat, "Weapon") || strstr(cat, "Dagger") || strstr(cat, "Shield") ||
                        strstr(cat, "Armor") || strstr(cat, "Helm") || strstr(cat, "Glove") ||
                        strstr(cat, "Boot") || strstr(cat, "Cloak") || strstr(cat, "Necklace") ||
                        strstr(cat, "Earring") || strstr(cat, "Ring") || strstr(cat, "Horse Gear"))
                    {
                        auto slotStillCurrent = [&]() {
                            uint16_t liveTid = 0;
                            int64_t liveQty = 0, liveInst = 0;
                            return sourceStillCurrent() &&
                                Read16(slot + kOff_InvSlot_TypeId, &liveTid) && liveTid == tid &&
                                Read64(slot + kOff_InvSlot_Quantity, &liveQty) && liveQty == qty &&
                                Read64(slot + kOff_ItemVal_InstanceId, &liveInst) && liveInst == inst &&
                                Player::Ready() && !IsTransactionActive();
                        };

                        if (!slotStillCurrent()) return;
                        if (!Equipment::EnsureSocketVector(slot)) continue;
                        const uintptr_t unlockedAddr = slot + socketOffset + 0x10;
                        uint8_t before = 0;
                        if (!Read8(unlockedAddr, &before) || before >= static_cast<uint32_t>(maxSock)) continue;

                        if (!slotStillCurrent()) return;
                        Equipment::OpenAllSockets(slot, maxSock);
                        uint8_t after = 0;
                        if (slotStillCurrent() && Read8(unlockedAddr, &after) &&
                            after > before && after <= static_cast<uint32_t>(maxSock))
                            ++count;
                    }
                }
            }
        };

        // These writes remain inline on the caller's thread. Revalidation narrows
        // stale-pointer exposure but does not serialize against engine mutations.
        processHolder(CurrentHolder(), false);
        processHolder(ServerHolder(), true);

        int eqUnlocked = 0;
        if (Player::Ready() && !IsTransactionActive())
            Equipment::UnlockAllGears(&eqUnlocked);

        if (Player::Ready() && !IsTransactionActive()) ForceRefresh();
        if (modifiedCount) *modifiedCount = count;
        LOG("inventory: Unlocked sockets (up to %d) on %d bag items and %d equipped pieces.", maxSock, count, eqUnlocked);
        return count > 0 || eqUnlocked > 0;
    }

    bool Inventory::RefineAllBagEquipment(int level, int* modifiedCount)
    {
        if (!InventoryWritesAllowed()) return false;
        if (modifiedCount) *modifiedCount = 0;
        if (level < 0 || level > kRefine_Max || !Player::Ready() || IsTransactionActive()) return false;
        int count = 0;

        uintptr_t visitedHolders[2] = {};
        int visitedCount = 0;

        auto processHolder = [&](uintptr_t h, bool server) {
            if (!Player::Ready() || IsTransactionActive()) return;
            if (h < kMinPointer || !HolderLooksValid(h)) return;
            for (int v = 0; v < visitedCount; ++v)
                if (visitedHolders[v] == h) return;
            visitedHolders[visitedCount++] = h;

            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(h + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return;
            if (!Read32(h + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return;

            const uintptr_t stride = SlotStride();
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

                auto sourceStillCurrent = [&]() {
                    uintptr_t liveBuckets = 0, liveBucket = 0, liveSlots = 0;
                    uint32_t liveBcount = 0;
                    uint16_t liveScount = 0;
                    return Player::Ready() && !IsTransactionActive() &&
                        (server ? ServerHolder() : CurrentHolder()) == h && SlotStride() == stride &&
                        ReadPtr(h + kOff_InvHolder_Buckets, &liveBuckets) && liveBuckets == buckets &&
                        Read32(h + kOff_InvHolder_Count, &liveBcount) && liveBcount == bcount &&
                        ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &liveBucket) && liveBucket == bucket &&
                        ReadPtr(bucket + kOff_InvBucket_Slots, &liveSlots) && liveSlots == slots &&
                        Read16(bucket + kOff_InvBucket_Count, &liveScount) && liveScount == scount;
                };

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * stride;
                    uint16_t tid = 0;
                    int64_t qty = 0, inst = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &qty) || qty <= 0) continue;
                    if (!Read64(slot + kOff_ItemVal_InstanceId, &inst) || inst <= 0) continue;

                    char key[64] = {};
                    char name[64] = {};
                    if (!KeyForType(tid, key, sizeof(key)) || !key[0]) continue;
                    DisplayNameForType(tid, name, sizeof(name));
                    const char* cat = DeduceCategoryFromItem(key, name);
                    if (!cat || !cat[0]) continue;

                    if ((strstr(cat, "Weapon") || strstr(cat, "Dagger") || strstr(cat, "Shield") ||
                         strstr(cat, "Armor") || strstr(cat, "Helm") || strstr(cat, "Glove") ||
                         strstr(cat, "Boot") || strstr(cat, "Cloak") || strstr(cat, "Necklace") ||
                         strstr(cat, "Earring") || strstr(cat, "Ring")) &&
                        !strstr(cat, "Tool") && !strstr(name, "Pickaxe") && !strstr(name, "Lantern"))
                    {
                        if (!sourceStillCurrent()) return;
                        uint16_t liveTid = 0, currentLevel = 0;
                        int64_t liveQty = 0, liveInst = 0;
                        if (!Read16(slot + kOff_InvSlot_TypeId, &liveTid) || liveTid != tid ||
                            !Read64(slot + kOff_InvSlot_Quantity, &liveQty) || liveQty != qty ||
                            !Read64(slot + kOff_ItemVal_InstanceId, &liveInst) || liveInst != inst) continue;
                        if (!Read16(slot + kOff_ItemVal_RefineLevel, &currentLevel) || currentLevel == level) continue;
                        if (!Player::Ready() || IsTransactionActive()) return;
                        if (Write16(slot + kOff_ItemVal_RefineLevel, static_cast<uint16_t>(level)))
                            ++count;
                    }
                }
            }
        };

        // Bag writes are still inline, not game-thread queued; header/identity
        // checks cannot eliminate the remaining check-to-write race.
        processHolder(CurrentHolder(), false);
        processHolder(ServerHolder(), true);

        int eqQueued = 0;
        if (Player::Ready() && !IsTransactionActive())
            Equipment::RefineAll(level, &eqQueued);

        if (Player::Ready() && !IsTransactionActive()) ForceRefresh();
        if (modifiedCount) *modifiedCount = count;
        LOG("inventory: Refined %d bag items to +%d; queued refinement for %d equipped pieces.", count, level, eqQueued);
        return count > 0 || eqQueued > 0;
    }
}
