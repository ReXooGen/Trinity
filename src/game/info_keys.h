#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include "info_table.h"
#include "../mem/scanner.h"

namespace trinity::game
{
    enum class InfoKeyTable { Item, Character };
    using InfoKeyHashFn = uint32_t (__fastcall*)(const char*, size_t);

    struct InfoKeyRegistryProfile
    {
        uintptr_t pointerGlobal = 0;
        uintptr_t countGlobal = 0;
        uintptr_t callback = 0;
        uintptr_t ownerVtable = 0;
    };

    namespace info_keys_detail
    {
        constexpr uint32_t kMaxEntries = 1000000;
        constexpr uint32_t kMaxBuckets = 100000;
        constexpr uint32_t kMaxRegistrations = 64;
        constexpr size_t kNameCapacity = 512;

        inline bool Span(uintptr_t address, size_t bytes)
        {
            return bytes && mem::IsValidUserPtr(address) && bytes - 1 <= mem::kMaxPointer - address;
        }

        inline bool Canonicalize(const char* name, char* out, size_t& length)
        {
            length = 0;
            if (!name) return false;
            for (size_t i = 0; i < kNameCapacity; ++i)
            {
                uint8_t c = 0;
                if (!mem::Read8(reinterpret_cast<uintptr_t>(name) + i, &c)) return false;
                if (!c) { out[i] = 0; length = i; return i != 0; }
                if (c < 0x20 || c > 0x7E || i == kNameCapacity - 1) return false;
                out[i] = static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
            }
            return false;
        }

        inline bool ModuleAddress(uintptr_t address, size_t bytes)
        {
            const auto& module = mem::GameModule();
            return module && address >= module.base && bytes <= module.size &&
                address - module.base <= module.size - bytes;
        }

        inline bool Executable(uintptr_t address)
        {
            MEMORY_BASIC_INFORMATION region{};
            if (!ModuleAddress(address, 1) || !VirtualQuery(reinterpret_cast<void*>(address), &region, sizeof(region)) ||
                region.State != MEM_COMMIT || (region.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
            const DWORD protection = region.Protect & 0xFF;
            return protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
                protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
        }

        inline uintptr_t Relative(uintptr_t instruction, size_t displacement, size_t length)
        {
            uint32_t raw = 0;
            if (!ModuleAddress(instruction, length) || !mem::Read32(instruction + displacement, &raw)) return 0;
            const int64_t target = static_cast<int64_t>(instruction + length) + static_cast<int32_t>(raw);
            return target > 0 && ModuleAddress(static_cast<uintptr_t>(target), 1) ? static_cast<uintptr_t>(target) : 0;
        }

        inline uintptr_t Unique(const char* pattern)
        {
            return mem::CountMatches(pattern, 2) == 1 ? mem::FindPattern(pattern) : 0;
        }

        inline InfoKeyHashFn NativeHash()
        {
            static const InfoKeyHashFn function = []() -> InfoKeyHashFn
            {
                const uintptr_t address = Unique(kSig_EngineStringHash_TU207);
                return Executable(address) ? reinterpret_cast<InfoKeyHashFn>(address) : nullptr;
            }();
            return function;
        }

        struct NameMap
        {
            uintptr_t descriptor = 0, buckets = 0, nodes = 0;
            uint32_t bucketCount = 0, count = 0;
        };

        inline bool ReadMap(uintptr_t descriptor, NameMap& map)
        {
            map = {};
            if (!Span(descriptor, 0x58)) return false;
            NameMap value{}; value.descriptor = descriptor;
            if (!mem::Read32(descriptor + 0x38, &value.bucketCount) ||
                !mem::Read32(descriptor + 0x3C, &value.count) ||
                !value.bucketCount || value.bucketCount > kMaxBuckets || !value.count || value.count > kMaxEntries ||
                !mem::ReadPtr(descriptor + 0x48, &value.buckets) || !mem::ReadPtr(descriptor + 0x50, &value.nodes) ||
                !Span(value.buckets, size_t{value.bucketCount} * 0x100) ||
                !Span(value.nodes, size_t{value.count} * sizeof(uintptr_t))) return false;
            map = value; return true;
        }

        inline bool SameMap(const NameMap& map)
        {
            NameMap current{};
            return ReadMap(map.descriptor, current) && current.buckets == map.buckets && current.nodes == map.nodes &&
                current.bucketCount == map.bucketCount && current.count == map.count;
        }

        struct NameNode
        {
            uintptr_t node = 0, object = 0, text = 0;
            uint32_t key = 0, cachedLength = 0;
        };

        inline bool ReadName(uintptr_t node, char* out, NameNode& value)
        {
            value = {}; value.node = node;
            if (!Span(node, 0x14) || !mem::ReadPtr(node + 8, &value.object) || !Span(value.object, 12) ||
                !mem::ReadPtr(value.object, &value.text) || !Span(value.text, kNameCapacity) ||
                !mem::Read32(value.object + 8, &value.cachedLength) || !mem::Read32(node + 0x10, &value.key) || !value.key)
                return false;
            for (size_t i = 0; i < kNameCapacity; ++i)
            {
                uint8_t c = 0;
                if (!mem::Read8(value.text + i, &c)) return false;
                if (!c)
                {
                    out[i] = 0;
                    return i && (value.cachedLength == UINT32_MAX || value.cachedLength == i);
                }
                // Published names are native byte strings (including UTF-8),
                // already lowercased by the registry callback; hash them verbatim.
                if (c < 0x20 || (c >= 'A' && c <= 'Z') || i == kNameCapacity - 1) return false;
                out[i] = static_cast<char>(c);
            }
            return false;
        }

        inline bool SameNode(const NameNode& node, const char* name)
        {
            NameNode current{}; char text[kNameCapacity]{};
            return ReadName(node.node, text, current) && current.object == node.object && current.text == node.text &&
                current.key == node.key && current.cachedLength == node.cachedLength && std::strcmp(text, name) == 0;
        }

        inline bool Lookup(const NameMap& map, const char* canonical, uint32_t hash, uint32_t& out)
        {
            const uintptr_t bucket = map.buckets + size_t{hash % map.bucketCount} * 0x100;
            uint32_t count = 0;
            if (!mem::Read32(bucket, &count) || count > 31 || count > map.count) return false;
            for (uint32_t i = 0; i < count; ++i)
            {
                const uintptr_t pair = bucket + 8 + size_t{i} * 8;
                uint32_t storedHash = 0, index = 0;
                if (!mem::Read32(pair, &storedHash) || !mem::Read32(pair + 4, &index) || index >= map.count) return false;
                if (storedHash != hash) continue;
                uintptr_t address = 0;
                if (!mem::ReadPtr(map.nodes + size_t{index} * 8, &address)) return false;
                NameNode node{}; char text[kNameCapacity]{};
                if (!ReadName(address, text, node)) return false;
                if (std::strcmp(text, canonical) != 0) continue;
                uint32_t nowCount = 0, nowHash = 0, nowIndex = 0; uintptr_t nowNode = 0;
                if (!SameMap(map) || !mem::Read32(bucket, &nowCount) || nowCount != count ||
                    !mem::Read32(pair, &nowHash) || nowHash != storedHash || !mem::Read32(pair + 4, &nowIndex) || nowIndex != index ||
                    !mem::ReadPtr(map.nodes + size_t{index} * 8, &nowNode) || nowNode != address || !SameNode(node, canonical)) return false;
                out = node.key; return true;
            }
            return false;
        }

        struct Registry
        {
            uintptr_t array = 0;
            uint32_t count = 0;
        };
        inline bool ReadRegistry(const InfoKeyRegistryProfile& profile, Registry& out)
        {
            out = {};
            return mem::IsValidUserPtr(profile.callback) && mem::IsValidUserPtr(profile.ownerVtable) &&
                mem::ReadPtr(profile.pointerGlobal, &out.array) && mem::Read32(profile.countGlobal, &out.count) &&
                out.count && out.count <= kMaxRegistrations && Span(out.array, size_t{out.count} * 0x20);
        }
        inline bool SameRegistry(const InfoKeyRegistryProfile& profile, const Registry& old, uintptr_t entry, uintptr_t owner)
        {
            Registry now{}; uintptr_t current = 0, callback = 0, vtable = 0;
            return ReadRegistry(profile, now) && now.array == old.array && now.count == old.count &&
                mem::ReadPtr(entry, &current) && current == owner && mem::ReadPtr(entry + 8, &callback) && callback == profile.callback &&
                mem::ReadPtr(owner, &vtable) && vtable == profile.ownerVtable;
        }

        struct ProfileSearch { InfoKeyRegistryProfile* profile; unsigned matches = 0; };
        inline bool MatchDescriptor(uintptr_t match, void* context)
        {
            auto& search = *static_cast<ProfileSearch*>(context);
            auto& profile = *search.profile;
            if (Relative(match, 2, 6) != profile.countGlobal || Relative(match + 23, 3, 7) != profile.pointerGlobal) return false;
            uint8_t prefix[3]{};
            if (!mem::ReadBytes(match - 10, prefix, 3) || prefix[0] != 0x48 || prefix[1] != 0x8D || prefix[2] != 0x05) return false;
            const uintptr_t callback = Relative(match + 16, 3, 7), vtable = Relative(match - 10, 3, 7);
            if (!Executable(callback) || !ModuleAddress(vtable, 8)) return false;
            profile.callback = callback; profile.ownerVtable = vtable;
            ++search.matches; return search.matches > 1;
        }
        struct PublishedDescriptorSearch
        {
            uintptr_t baseVtable = 0, callback = 0, publishedVtable = 0;
            unsigned matches = 0;
        };
        inline bool MatchPublishedDescriptor(uintptr_t match, void* context)
        {
            auto& search = *static_cast<PublishedDescriptorSearch*>(context);
            const uintptr_t baseCtor = Relative(match + 13, 1, 5);
            uint8_t vtableOp[10]{}, callbackOp[11]{};
            if (!Executable(match) || !Executable(baseCtor) ||
                !mem::ReadBytes(baseCtor + 0x2D, vtableOp, sizeof(vtableOp)) ||
                vtableOp[0] != 0x48 || vtableOp[1] != 0x8D || vtableOp[2] != 0x05 ||
                vtableOp[7] != 0x48 || vtableOp[8] != 0x89 || vtableOp[9] != 0x01 ||
                Relative(baseCtor + 0x2D, 3, 7) != search.baseVtable ||
                !mem::ReadBytes(baseCtor + 0x86, callbackOp, sizeof(callbackOp)) ||
                callbackOp[0] != 0x48 || callbackOp[1] != 0x8D || callbackOp[2] != 0x05 ||
                callbackOp[7] != 0x49 || callbackOp[8] != 0x89 || callbackOp[9] != 0x43 || callbackOp[10] != 0x90 ||
                Relative(baseCtor + 0x86, 3, 7) != search.callback) return false;
            const uintptr_t vtable = Relative(match + 19, 3, 7);
            if (!ModuleAddress(vtable, 8) || (vtable & 7) || vtable == search.baseVtable) return false;
            search.publishedVtable = vtable;
            return ++search.matches > 1;
        }
        inline InfoKeyRegistryProfile FindProfile(InfoKeyTable table)
        {
            InfoKeyRegistryProfile profile{};
            const bool character = table == InfoKeyTable::Character;
            const uintptr_t consumer = Unique(character ? kSig_CharacterAuthoredKeyConsumer : kSig_ItemAuthoredKeyConsumer);
            if (!consumer) return {};
            const uintptr_t call = consumer + (character ? 16 : 10);
            uint8_t opcode = 0;
            if (!mem::Read8(call, &opcode) || opcode != 0xE8) return {};
            const uintptr_t entry = Relative(call, 1, 5);
            if (!Executable(entry) || !mem::Read8(entry, &opcode) || opcode != 0xE9) return {};
            const uintptr_t implementation = Relative(entry, 1, 5);
            if (!Executable(implementation)) return {};
            uint8_t countOp[2]{}, pointerOp[3]{};
            const uintptr_t count = implementation + 0x24;
            uintptr_t pointer = implementation + (character ? 0x70 : 0x60);
            if (!mem::ReadBytes(count, countOp, 2) || countOp[0] != 0x8B || countOp[1] != 0x05) return {};
            if (!mem::ReadBytes(pointer, pointerOp, 3) || pointerOp[0] != 0x48 || pointerOp[1] != 0x8B || pointerOp[2] != 0x0D)
            {
                // PE 4090 (TU 2.07.03): Character registry loop places `mov rcx, [rip+ptr]` at +0x60.
                if (!character) return {};
                pointer = implementation + 0x60;
                if (!mem::ReadBytes(pointer, pointerOp, 3) || pointerOp[0] != 0x48 || pointerOp[1] != 0x8B || pointerOp[2] != 0x0D) return {};
            }
            profile.countGlobal = Relative(count, 2, 6); profile.pointerGlobal = Relative(pointer, 3, 7);
            if (!profile.countGlobal || !profile.pointerGlobal) return {};
            ProfileSearch search{&profile};
            mem::FindPatternIf(kSig_AuthoredKeyDescriptorUnregister, MatchDescriptor, &search);
            if (search.matches != 1) return {};
            PublishedDescriptorSearch published{profile.ownerVtable, profile.callback};
            mem::FindPatternIf(kSig_AuthoredKeyPublishedDescriptorCtor, MatchPublishedDescriptor, &published);
            if (published.matches != 1) return {};
            profile.ownerVtable = published.publishedVtable;
            return profile;
        }
        inline const InfoKeyRegistryProfile& Profile(InfoKeyTable table)
        {
            static const InfoKeyRegistryProfile item = FindProfile(InfoKeyTable::Item);
            static const InfoKeyRegistryProfile character = FindProfile(InfoKeyTable::Character);
            return table == InfoKeyTable::Character ? character : item;
        }
    }

    inline bool HashAuthoredInfoNameLower(const char* name, uint32_t& outHash)
    {
        outHash = 0; char canonical[info_keys_detail::kNameCapacity]{}; size_t length = 0;
        const auto hash = info_keys_detail::NativeHash();
        if (!hash || !info_keys_detail::Canonicalize(name, canonical, length)) return false;
        outHash = hash(canonical, length); return true;
    }

    // Descriptor provenance is the caller's contract (Scene table or validated registry owner).
    inline bool ResolveAuthoredInfoKeyInDescriptor(uintptr_t descriptor, const char* name, uint32_t& outKey, InfoKeyHashFn hash)
    {
        outKey = 0; char canonical[info_keys_detail::kNameCapacity]{}; size_t length = 0;
        info_keys_detail::NameMap map{};
        return hash && info_keys_detail::Canonicalize(name, canonical, length) && info_keys_detail::ReadMap(descriptor, map) &&
            info_keys_detail::Lookup(map, canonical, hash(canonical, length), outKey);
    }
    inline bool ResolveAuthoredInfoKeyInDescriptor(uintptr_t descriptor, const char* name, uint32_t& outKey)
    {
        return ResolveAuthoredInfoKeyInDescriptor(descriptor, name, outKey, info_keys_detail::NativeHash());
    }

    inline bool ReadAuthoredInfoNameInDescriptor(uintptr_t descriptor, uint32_t actualKey, char* out, size_t n, InfoKeyHashFn hash)
    {
        if (!out || !n) return false;
        out[0] = 0; info_keys_detail::NameMap map{};
        if (!hash || !actualKey || !info_keys_detail::ReadMap(descriptor, map)) return false;
        for (uint32_t index = 0; index < map.count; ++index)
        {
            uintptr_t address = 0;
            if (!mem::ReadPtr(map.nodes + size_t{index} * 8, &address)) return false;
            if (!address) continue;
            uint32_t key = 0;
            if (!mem::Read32(address + 0x10, &key)) return false;
            if (key != actualKey) continue;
            info_keys_detail::NameNode node{}; char text[info_keys_detail::kNameCapacity]{};
            if (!info_keys_detail::ReadName(address, text, node)) return false;
            const size_t length = std::strlen(text); uint32_t resolved = 0;
            if (length >= n || !info_keys_detail::Lookup(map, text, hash(text, length), resolved) || resolved != actualKey ||
                !info_keys_detail::SameNode(node, text) || !info_keys_detail::SameMap(map)) return false;
            std::memcpy(out, text, length + 1); return true;
        }
        return false;
    }
    inline bool ReadAuthoredInfoNameInDescriptor(uintptr_t descriptor, uint32_t actualKey, char* out, size_t n)
    {
        return ReadAuthoredInfoNameInDescriptor(descriptor, actualKey, out, n, info_keys_detail::NativeHash());
    }

    inline bool ResolveAuthoredInfoKey(const InfoKeyRegistryProfile& profile, const char* name, uint32_t& outKey, InfoKeyHashFn hash)
    {
        outKey = 0; info_keys_detail::Registry registry{};
        if (!info_keys_detail::ReadRegistry(profile, registry)) return false;
        for (uint32_t i = 0; i < registry.count; ++i)
        {
            const uintptr_t entry = registry.array + size_t{i} * 0x20;
            uintptr_t owner = 0, callback = 0, vtable = 0;
            if (!mem::ReadPtr(entry, &owner) || !mem::ReadPtr(entry + 8, &callback) || callback != profile.callback ||
                !mem::ReadPtr(owner, &vtable) || vtable != profile.ownerVtable) return false;
            uint32_t key = 0;
            if (!ResolveAuthoredInfoKeyInDescriptor(owner, name, key, hash)) continue;
            if (!info_keys_detail::SameRegistry(profile, registry, entry, owner)) return false;
            outKey = key; return true;
        }
        return false;
    }
    inline bool ResolveAuthoredInfoKey(InfoKeyTable table, const char* name, uint32_t& outKey)
    {
        return ResolveAuthoredInfoKey(info_keys_detail::Profile(table), name, outKey, info_keys_detail::NativeHash());
    }
    inline bool ReadAuthoredInfoName(const InfoKeyRegistryProfile& profile, uint32_t key, char* out, size_t n, InfoKeyHashFn hash)
    {
        if (!out || !n) return false;
        out[0] = 0; info_keys_detail::Registry registry{};
        if (!info_keys_detail::ReadRegistry(profile, registry)) return false;
        for (uint32_t i = 0; i < registry.count; ++i)
        {
            const uintptr_t entry = registry.array + size_t{i} * 0x20;
            uintptr_t owner = 0, callback = 0, vtable = 0;
            if (!mem::ReadPtr(entry, &owner) || !mem::ReadPtr(entry + 8, &callback) || callback != profile.callback ||
                !mem::ReadPtr(owner, &vtable) || vtable != profile.ownerVtable) return false;
            if (!ReadAuthoredInfoNameInDescriptor(owner, key, out, n, hash)) continue;
            if (info_keys_detail::SameRegistry(profile, registry, entry, owner)) return true;
            out[0] = 0; return false;
        }
        return false;
    }
    inline bool ReadAuthoredInfoName(InfoKeyTable table, uint32_t key, char* out, size_t n)
    {
        return ReadAuthoredInfoName(info_keys_detail::Profile(table), key, out, n, info_keys_detail::NativeHash());
    }

    inline bool ResolveInfoRowByKey(uintptr_t table, uint32_t actualKey, uint16_t& outRow)
    {
        outRow = UINT16_MAX;
        uint32_t buckets = 0, size = 0; uintptr_t bucketArray = 0, nodes = 0;
        InfoTableView rows{};
        if (!info_keys_detail::Span(table, 0x78) || !ReadInfoTable(table, rows, true) || rows.count > 65536 ||
            !mem::Read32(table + 0x58, &buckets) || !buckets || buckets > info_keys_detail::kMaxBuckets ||
            !mem::Read32(table + 0x5C, &size) || !size || size > info_keys_detail::kMaxEntries ||
            !mem::ReadPtr(table + 0x68, &bucketArray) || !info_keys_detail::Span(bucketArray, size_t{buckets} * 0x100) ||
            !mem::ReadPtr(table + 0x70, &nodes) || !info_keys_detail::Span(nodes, size_t{size} * 8)) return false;
        const uintptr_t bucket = bucketArray + size_t{actualKey % buckets} * 0x100;
        uint32_t count = 0;
        if (!mem::Read32(bucket, &count) || count > 31 || count > size) return false;
        for (uint32_t i = 0; i < count; ++i)
        {
            const uintptr_t pair = bucket + 8 + size_t{i} * 8;
            uint32_t key = 0, index = 0, stored = 0; uintptr_t node = 0;
            if (!mem::Read32(pair, &key) || !mem::Read32(pair + 4, &index) || index >= size) return false;
            if (key != actualKey) continue;
            uint16_t row = UINT16_MAX;
            if (!mem::ReadPtr(nodes + size_t{index} * 8, &node) || !info_keys_detail::Span(node, 10) ||
                !mem::Read32(node + 4, &stored) || stored != actualKey || !mem::Read16(node + 8, &row) ||
                row == UINT16_MAX || row >= rows.count) return false;
            InfoTableView current{}; uint32_t nowBuckets = 0, nowSize = 0, nowCount = 0, nowKey = 0, nowIndex = 0;
            uintptr_t nowArray = 0, nowNodes = 0, nowNode = 0; uint16_t nowRow = 0;
            if (!ReadInfoTable(table, current, true) || current.rows != rows.rows || current.count != rows.count ||
                !mem::Read32(table + 0x58, &nowBuckets) || nowBuckets != buckets ||
                !mem::Read32(table + 0x5C, &nowSize) || nowSize != size ||
                !mem::ReadPtr(table + 0x68, &nowArray) || nowArray != bucketArray ||
                !mem::ReadPtr(table + 0x70, &nowNodes) || nowNodes != nodes ||
                !mem::Read32(bucket, &nowCount) || nowCount != count || !mem::Read32(pair, &nowKey) || nowKey != actualKey ||
                !mem::Read32(pair + 4, &nowIndex) || nowIndex != index ||
                !mem::ReadPtr(nodes + size_t{index} * 8, &nowNode) || nowNode != node ||
                !mem::Read32(node + 4, &nowKey) || nowKey != actualKey || !mem::Read16(node + 8, &nowRow) || nowRow != row) return false;
            outRow = row; return true;
        }
        return false;
    }
}
