#pragma once

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include "../mem/safe_memory.h"
#include "../mem/scanner.h"

namespace trinity::game
{
    struct EquipTableDesc
    {
        uintptr_t desc = 0;
        uintptr_t array = 0;
        uint32_t count = 0;
        uintptr_t stride = 0xD0;
        uintptr_t tagOffset = 0xC8;
        bool valid = false;
    };

    inline bool IsEquipmentPointer(uintptr_t p)
    {
        return p >= 0x100000000ULL && p <= 0x7FFFFFFFFFFFULL;
    }

    enum class NativeEquipKind { Unknown, Client, Server, Common };

    // MSVC x64 RTTI: a primary vtable's preceding qword is its COL.
    // Keep this separate from the table-shape heuristic: arbitrary arrays of
    // pointers can otherwise masquerade as item values and receive +0x0A writes.
    inline NativeEquipKind ReadEquipVtableKind(uintptr_t vt, uintptr_t image, size_t imageSize)
    {
        if (!image || imageSize < 0x1000) return NativeEquipKind::Unknown;
        auto inImage = [=](uintptr_t p, size_t bytes) {
            return p >= image && bytes <= imageSize && p - image <= imageSize - bytes;
        };
        uintptr_t col = 0;
        uint32_t signature = 0, offset = 0, typeRva = 0, selfRva = 0;
        if (vt < 8 || !inImage(vt - 8, 16) ||
            !mem::ReadPtr(vt - 8, &col) || !inImage(col, 24) ||
            !mem::Read32(col, &signature) || signature != 1 ||
            !mem::Read32(col + 4, &offset) || offset != 0 ||
            !mem::Read32(col + 12, &typeRva) || !mem::Read32(col + 20, &selfRva) ||
            selfRva != col - image || !inImage(image + typeRva, 80))
            return NativeEquipKind::Unknown;
        char name[96] = {};
        if (!mem::ReadCString(image + typeRva + 16, name, sizeof(name))) return NativeEquipKind::Unknown;
        NativeEquipKind kind = NativeEquipKind::Unknown;
        if (std::strcmp(name, ".?AVClientEquipSlotActorComponent@pa@@") == 0)
            kind = NativeEquipKind::Client;
        else if (std::strcmp(name, ".?AVServerEquipSlotActorComponent@pa@@") == 0)
            kind = NativeEquipKind::Server;
        else if (std::strcmp(name, ".?AVCommonEquipSlotActorComponent@pa@@") == 0)
            kind = NativeEquipKind::Common;
        return kind;
    }

    struct NativeEquipVtableProfile
    {
        uintptr_t image = 0;
        size_t imageSize = 0;
        uintptr_t client = 0, server = 0, common = 0;
        bool valid = false;
    };

    namespace equipment_detail
    {
        inline bool InImage(uintptr_t address, size_t bytes, uintptr_t image, size_t size)
        {
            return image && size && image <= mem::kMaxPointer && size - 1 <= mem::kMaxPointer - image &&
                address >= image && bytes <= size && address - image <= size - bytes;
        }

        inline bool Executable(uintptr_t address, uintptr_t image, size_t size)
        {
            MEMORY_BASIC_INFORMATION region{};
            if (!InImage(address, 1, image, size) ||
                !VirtualQuery(reinterpret_cast<void*>(address), &region, sizeof(region)) ||
                region.State != MEM_COMMIT || (region.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
            const DWORD access = region.Protect & 0xFF;
            return access == PAGE_EXECUTE || access == PAGE_EXECUTE_READ ||
                access == PAGE_EXECUTE_READWRITE || access == PAGE_EXECUTE_WRITECOPY;
        }

        inline uintptr_t Relative(uintptr_t instruction, size_t displacement, size_t length,
                                  uintptr_t image, size_t size)
        {
            uint32_t raw = 0;
            if (!InImage(instruction, length, image, size) ||
                displacement > length || sizeof(raw) > length - displacement ||
                !mem::Read32(instruction + displacement, &raw)) return 0;
            const int64_t target = static_cast<int64_t>(instruction + length) + static_cast<int32_t>(raw);
            return target > 0 && InImage(static_cast<uintptr_t>(target), 1, image, size)
                ? static_cast<uintptr_t>(target) : 0;
        }

        inline uintptr_t Unique(const char* pattern, uintptr_t image, size_t size)
        {
            struct Matches { uintptr_t address = 0; unsigned count = 0; } matches;
            mem::FindPatternIf(pattern, {image, size}, [](uintptr_t address, void* context) {
                auto& found = *static_cast<Matches*>(context);
                found.address = address;
                return ++found.count == 2;
            }, &matches);
            return matches.count == 1 && Executable(matches.address, image, size) ? matches.address : 0;
        }
    }

    inline NativeEquipVtableProfile ResolveNativeEquipVtableProfile(uintptr_t image, size_t imageSize)
    {
        using namespace equipment_detail;
        if (imageSize < 0x1000 || !InImage(image, imageSize, image, imageSize)) return {};
        const uintptr_t client = Unique(kSig_EquipClientCtor_TU207, image, imageSize);
        const uintptr_t server = Unique(kSig_EquipServerCtor_TU207, image, imageSize);
        if (!client || !server) return {};

        // Both derived factories must invoke this very common constructor body.
        const uintptr_t clientCtor = Relative(client + 3, 1, 5, image, imageSize);
        const uintptr_t serverCtor = Relative(server + 3, 1, 5, image, imageSize);
        uint8_t opcode = 0;
        if (!clientCtor || clientCtor != serverCtor || !Executable(clientCtor, image, imageSize) ||
            !mem::Read8(clientCtor, &opcode) || opcode != 0xE9) return {};
        const uintptr_t commonEntry = Relative(clientCtor, 1, 5, image, imageSize);
        if (!commonEntry || !Executable(commonEntry, image, imageSize)) return {};

        uintptr_t common = Unique(kSig_EquipCommonCtor_TU207, image, imageSize);
        if (common)
        {
            if (common - image < 0x12 || commonEntry != common - 0x12) return {};
        }
        else
        {
            // PE 4090 (TU 2.07.03): the packer obfuscates `mov eax, 0xFFFF` into
            // `mov eax, [rip+const]; xor eax, mask` right before `mov word ptr [rcx+28h], ax`.
            // Verify the exact 26-byte common body prefix at commonEntry+0x12 AND
            // prove the decrypted immediate written to [rcx+28h] equals 0xFFFF.
            const uintptr_t body = commonEntry + 0x12;
            uint8_t bytes[41]{};
            static constexpr uint8_t kPrefix[19] = {
                0x45, 0x31, 0xC9, 0x4C, 0x89, 0x49, 0x08, 0x66, 0x44, 0x89,
                0x49, 0x10, 0x44, 0x88, 0x49, 0x12, 0x48, 0x8D, 0x05
            };
            if (!InImage(body, sizeof(bytes), image, imageSize) ||
                !mem::ReadBytes(body, bytes, sizeof(bytes)) ||
                std::memcmp(bytes, kPrefix, sizeof(kPrefix)) != 0 ||
                bytes[23] != 0x48 || bytes[24] != 0x89 || bytes[25] != 0x01)
                return {};
            const bool plainFfff =
                bytes[26] == 0xB8 && bytes[27] == 0xFF && bytes[28] == 0xFF &&
                bytes[29] == 0x00 && bytes[30] == 0x00 &&
                bytes[31] == 0x66 && bytes[32] == 0x89 && bytes[33] == 0x41 && bytes[34] == 0x28;
            bool obfFfff = false;
            if (!plainFfff && bytes[26] == 0x8B && bytes[27] == 0x05 && bytes[32] == 0x35 &&
                bytes[37] == 0x66 && bytes[38] == 0x89 && bytes[39] == 0x41 && bytes[40] == 0x28)
            {
                const uintptr_t constAddr = Relative(body + 26, 2, 6, image, imageSize);
                uint32_t encoded = 0, mask = 0;
                std::memcpy(&mask, bytes + 33, sizeof(mask));
                obfFfff = constAddr && InImage(constAddr, sizeof(encoded), image, imageSize) &&
                          mem::Read32(constAddr, &encoded) && (encoded ^ mask) == 0xFFFFu;
            }
            if (!plainFfff && !obfFfff) return {};
            common = body;
        }

        NativeEquipVtableProfile profile{image, imageSize,
            Relative(client + kOff_EquipClientCtor_TU207_Lea, 3, 7, image, imageSize),
            Relative(server + kOff_EquipServerCtor_TU207_Lea, 3, 7, image, imageSize),
            Relative(common + kOff_EquipCommonCtor_TU207_Lea, 3, 7, image, imageSize), false};
        if (!profile.client || !profile.server || !profile.common || profile.client == profile.server ||
            profile.client == profile.common || profile.server == profile.common) return {};
        for (uintptr_t vt : {profile.client, profile.server, profile.common})
        {
            if ((vt & 7) || !InImage(vt, 0x148, image, imageSize)) return {};
            for (uintptr_t offset : {uintptr_t{0}, uintptr_t{8}, uintptr_t{0x10}, uintptr_t{0x140}})
            {
                uintptr_t member = 0, commonMember = 0;
                if (!mem::ReadPtr(vt + offset, &member) || !Executable(member, image, imageSize)) return {};
                if (offset && (!mem::ReadPtr(profile.common + offset, &commonMember) || member != commonMember))
                    return {};
            }
        }
        profile.valid = true;
        return profile;
    }

    inline NativeEquipKind ReadEquipProfileKind(uintptr_t vt, uintptr_t image, size_t imageSize,
                                               const NativeEquipVtableProfile& profile)
    {
        if (!profile.valid || profile.image != image || profile.imageSize != imageSize ||
            !profile.client || !profile.server || !profile.common || profile.client == profile.server ||
            profile.client == profile.common || profile.server == profile.common ||
            !equipment_detail::InImage(profile.client, 0x148, image, imageSize) ||
            !equipment_detail::InImage(profile.server, 0x148, image, imageSize) ||
            !equipment_detail::InImage(profile.common, 0x148, image, imageSize) ||
            !equipment_detail::InImage(vt, 0x148, image, imageSize)) return NativeEquipKind::Unknown;
        if (vt == profile.client) return NativeEquipKind::Client;
        if (vt == profile.server) return NativeEquipKind::Server;
        if (vt == profile.common) return NativeEquipKind::Common;
        return NativeEquipKind::Unknown;
    }

    inline bool EquipmentOwnerLinked(uintptr_t comp)
    {
        uintptr_t owner = 0, sub = 0, back = 0;
        return mem::ReadPtr(comp + 8, &owner) && IsEquipmentPointer(owner) &&
            mem::ReadPtr(owner + 0x68, &sub) && IsEquipmentPointer(sub) &&
            mem::ReadPtr(sub + 0x38, &back) && back == comp;
    }

    inline NativeEquipKind ReadNativeEquipKind(uintptr_t comp, uintptr_t image, size_t imageSize,
                                              const NativeEquipVtableProfile& profile)
    {
        uintptr_t vt = 0;
        if (!IsEquipmentPointer(comp) || !mem::ReadPtr(comp, &vt)) return NativeEquipKind::Unknown;
        NativeEquipKind kind = ReadEquipVtableKind(vt, image, imageSize);
        if (kind == NativeEquipKind::Unknown) kind = ReadEquipProfileKind(vt, image, imageSize, profile);
        return kind != NativeEquipKind::Unknown && EquipmentOwnerLinked(comp) ? kind : NativeEquipKind::Unknown;
    }

    inline NativeEquipKind ReadNativeEquipKind(uintptr_t comp, uintptr_t image, size_t imageSize)
    {
        uintptr_t vt = 0;
        if (!IsEquipmentPointer(comp) || !mem::ReadPtr(comp, &vt)) return NativeEquipKind::Unknown;
        const NativeEquipKind kind = ReadEquipVtableKind(vt, image, imageSize);
        if (kind != NativeEquipKind::Unknown)
            return EquipmentOwnerLinked(comp) ? kind : NativeEquipKind::Unknown;
        return ReadNativeEquipKind(comp, image, imageSize, ResolveNativeEquipVtableProfile(image, imageSize));
    }

    inline const NativeEquipVtableProfile& CachedNativeEquipVtableProfile(uintptr_t image, size_t imageSize)
    {
        static const NativeEquipVtableProfile profile = ResolveNativeEquipVtableProfile(image, imageSize);
        return profile;
    }

    inline void WarmNativeEquipVtableProfile()
    {
        static const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        static const uint32_t imageSize = [] {
            uint32_t peOffset = 0, size = 0;
            if (mem::Read32(image + 0x3C, &peOffset) && peOffset <= 0x1000)
                mem::Read32(image + peOffset + 24 + 56, &size);
            return size;
        }();
        (void)CachedNativeEquipVtableProfile(image, imageSize);
    }

    inline NativeEquipKind GetNativeEquipKind(uintptr_t comp)
    {
        static const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        static const uint32_t imageSize = [] {
            uint32_t peOffset = 0, size = 0;
            if (mem::Read32(image + 0x3C, &peOffset) && peOffset <= 0x1000)
                mem::Read32(image + peOffset + 24 + 56, &size);
            return size;
        }();
        uintptr_t vt = 0;
        if (!IsEquipmentPointer(comp) || !mem::ReadPtr(comp, &vt) || vt < image || vt - image >= imageSize)
            return NativeEquipKind::Unknown;
        // Only immutable module RTTI is cached. Heap owners are checked every use.
        struct ClassCache { uintptr_t vt; NativeEquipKind kind; };
        static thread_local ClassCache cache[256]{};
        const size_t slot = ((vt >> 3) ^ (vt >> 11)) & 255u;
        NativeEquipKind kind = NativeEquipKind::Unknown;
        if (cache[slot].vt == vt)
        {
            kind = cache[slot].kind;
        }
        else
        {
            // Fast path on COL-free builds: 3 pointer comparisons against the
            // constructor-derived profile, falling back to MSVC RTTI on legacy builds.
            const NativeEquipVtableProfile& profile = CachedNativeEquipVtableProfile(image, imageSize);
            if (profile.valid)
                kind = ReadEquipProfileKind(vt, image, imageSize, profile);
            if (kind == NativeEquipKind::Unknown)
                kind = ReadEquipVtableKind(vt, image, imageSize);
            cache[slot] = { vt, kind };
        }
        return kind != NativeEquipKind::Unknown && EquipmentOwnerLinked(comp) ? kind : NativeEquipKind::Unknown;
    }

    inline bool IsNativeClientEquip(uintptr_t comp)
    {
        return GetNativeEquipKind(comp) == NativeEquipKind::Client;
    }

    inline EquipTableDesc ReadNativeEquipmentTableLayout(uintptr_t comp)
    {
        EquipTableDesc out{};
        uintptr_t desc = 0, array = 0;
        uint32_t count = 0;
        if (!mem::ReadPtr(comp + 0xA0, &desc) || !IsEquipmentPointer(desc) ||
            !mem::ReadPtr(desc + 8, &array) || !IsEquipmentPointer(array) ||
            !mem::Read32(desc + 0x10, &count) || count == 0 || count > 64)
            return out;
        uint32_t tags = 0;
        unsigned items = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const uintptr_t entry = array + i * uintptr_t{0xD0};
            uint16_t type = 0, tag = 0;
            if (!mem::Read16(entry + 8, &type)) return out;
            if (!type || type == 0xFFFF) continue;
            if (!mem::Read16(entry + 0xC8, &tag) || tag >= 32 || (tags & (1u << tag))) return out;
            tags |= 1u << tag;
            ++items;
        }
        if (items) out = { desc, array, count, 0xD0, 0xC8, true };
        return out;
    }

    inline EquipTableDesc ReadNativeEquipmentTable(uintptr_t comp)
    {
        if (GetNativeEquipKind(comp) == NativeEquipKind::Unknown) return {};
        // TU 2.02 native dye/equipment paths use precisely +0xA0 / 0xD0 / +0xC8 (TU 2.04).
        // A different plausible field is not another supported native layout.
        return ReadNativeEquipmentTableLayout(comp);
    }

    inline EquipTableDesc ReadNativeEquipmentTable(uintptr_t comp, uintptr_t image, size_t imageSize,
                                                   const NativeEquipVtableProfile& profile)
    {
        if (ReadNativeEquipKind(comp, image, imageSize, profile) == NativeEquipKind::Unknown) return {};
        return ReadNativeEquipmentTableLayout(comp);
    }

    // Fixed native ownership routes, also used for read-only mount discovery.
    // Never probe arbitrary subcomponent fields for a table-shaped allocation.
    inline uintptr_t NativeEquipmentFromRoot(uintptr_t root)
    {
        if (!IsEquipmentPointer(root)) return 0;
        if (ReadNativeEquipmentTable(root).valid) return root;
        uintptr_t sub = root;
        for (unsigned depth = 0; depth < 3; ++depth)
        {
            uintptr_t comp = 0;
            if (mem::ReadPtr(sub + 0x38, &comp) && ReadNativeEquipmentTable(comp).valid)
                return comp;
            uintptr_t next = 0;
            if (!mem::ReadPtr(sub + 0x68, &next) || !IsEquipmentPointer(next) || next == sub) break;
            sub = next;
        }
        return 0;
    }

    // Identity, profiles and editors must agree on the same table and layout.
    // A plausible descriptor alone is not enough after object reuse on reload.
    inline EquipTableDesc ReadEquipmentTable(uintptr_t comp)
    {
        EquipTableDesc best{};
        if (!IsEquipmentPointer(comp)) return best;
        int bestScore = 0;
        const uintptr_t tableOffsets[] = { 0xA0, 0x90, 0x88, 0x80, 0x50, 0x78, 0x38, 0x40, 0x48, 0x60, 0x70 };
        const uintptr_t strides[] = { 0xD0, 0xC8 };
        for (uintptr_t offset : tableOffsets)
        {
            uintptr_t desc = 0, array = 0;
            uint32_t count = 0;
            if (!mem::ReadPtr(comp + offset, &desc) || !IsEquipmentPointer(desc) ||
                !mem::ReadPtr(desc + kOff_EquipTable_Array, &array) || !IsEquipmentPointer(array) ||
                !mem::Read32(desc + kOff_EquipTable_Count, &count) || count == 0 || count > 64)
                continue;

            for (uintptr_t stride : strides)
            {
                const uintptr_t tagOffset = stride - 8;
                int items = 0;
                uint32_t tagMask = 0;
                bool valid = true;
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uintptr_t entry = array + static_cast<uintptr_t>(i) * stride;
                    uint16_t type = 0, tag = 0;
                    if (!mem::Read16(entry + kOff_InvSlot_TypeId, &type))
                    {
                        valid = false;
                        break;
                    }
                    if (type == 0 || type == kInvSlot_EmptyType) continue;
                    if (!mem::Read16(entry + tagOffset, &tag) || tag >= 32)
                    {
                        valid = false;
                        break;
                    }
                    ++items;
                    tagMask |= 1u << tag;
                }
                int distinct = 0;
                for (uint32_t mask = tagMask; mask; mask &= mask - 1) ++distinct;
                const int score = distinct * 100 + items;
                if (valid && items && score > bestScore)
                {
                    bestScore = score;
                    best = { desc, array, count, stride, tagOffset, true };
                }
            }
        }
        return best;
    }
}
