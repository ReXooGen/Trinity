#include "dlc_items.h"
#include "dlc_browse.h"
#include "item_names.h"

#include <Windows.h>
#include <charconv>
#include <cstring>
#include <utility>

namespace trinity::game::dlc
{
    namespace
    {
        // PE4014 serialized streams are little endian and unaligned. Keep failures
        // sticky: no detail is published until the entire supported subset fits.
        struct Reader
        {
            const uint8_t* data;
            size_t left;
            bool ok = true;

            const uint8_t* take(size_t n)
            {
                if (!ok || n > left) { ok = false; return nullptr; }
                const auto* p = data;
                data += n;
                left -= n;
                return p;
            }

            template<class T> T read()
            {
                T value{};
                if (auto p = take(sizeof(value))) std::memcpy(&value, p, sizeof(value));
                return value;
            }

            uint32_t count(size_t stride, uint32_t limit = 64)
            {
                const auto n = read<uint32_t>();
                if (n > limit || n > left / stride) { ok = false; return 0; }
                return n;
            }

            bool flag()
            {
                const auto v = read<uint8_t>();
                if (v > 1) ok = false;
                return v == 1;
            }

            std::string_view text()
            {
                auto n = count(1, 16384);
                const auto* p = reinterpret_cast<const char*>(take(n));
                if (!p || !n) return {};
                if (!p[n - 1]) --n;
                if (n && (std::memchr(p, 0, n) || !MultiByteToWideChar(CP_UTF8,
                    MB_ERR_INVALID_CHARS, p, static_cast<int>(n), nullptr, 0))) ok = false;
                return {p, n};
            }

            uint64_t localized()
            {
                read<uint8_t>();
                const auto token = read<uint64_t>();
                text(); // Decimal token spelling on this build, not a translated label.
                return token;
            }
        };

        template<class T> void number(Detail& d, const char* label, T value)
        {
            d.fields.push_back({label, std::to_string(value)});
        }

        void link(Detail& d, const char* label, const char* table, uint32_t key)
        {
            if (key) d.refs.push_back({label, table, key, None, {}});
        }

        bool group(Reader& r, Detail& d)
        {
            r.take(5); // four flags and itemCageType after isBlocked
            const auto order = r.read<uint16_t>();
            const auto icon = r.read<uint32_t>();
            const auto name = r.localized();
            const auto children = r.count(2, 512);
            const auto* childData = r.take(children * 2);
            const auto members = r.count(4, 8192);
            const auto* memberData = r.take(members * 4);
            const auto types = r.count(1);
            if (!r.ok || r.left != types) return false;

            d.fields.reserve(4 + types);
            number(d, "Order", order);
            number(d, "Name token", name);
            number(d, "Child groups", children);
            number(d, "Members", members);
            for (uint32_t i = 0; i < types; ++i) number(d, "Category type", r.read<uint8_t>());
            d.refs.reserve(children + members + (icon != 0));
            link(d, "Group icon", "stringinfo", icon);
            Reader groups{childData, children * 2}, items{memberData, members * 4};
            for (uint32_t i = 0; i < children; ++i)
                link(d, "Child group", "itemgroupinfo", groups.read<uint16_t>());
            for (uint32_t i = 0; i < members; ++i)
                link(d, "Member", "iteminfo", items.read<uint32_t>());
            return true;
        }

        bool usage(Reader& r, Detail& d)
        {
            constexpr uint32_t BlankString = 0xEAC5E173u;
            const auto variant = r.read<uint8_t>();
            if (variant >= 25 || !r.take(18)) return false;
            number(d, "Use variant", variant);
            // ItemUseInfoData common reader. Nested conditions are polymorphic;
            // do not search past them for a plausible skill key.
            const auto conditions = r.count(6, 256);
            number(d, "Nested entries", conditions);
            if (!conditions && variant == 0)
            {
                const auto n = r.count(8);
                for (uint32_t i = 0; i < n; ++i)
                {
                    link(d, "Use skill", "skill", r.read<uint32_t>());
                    r.take(4);
                }
                return r.ok && !r.left;
            }
            if (!conditions && variant == 2)
            {
                // Permanent-unlock / drop-grant use arm:
                //   hasDropSet==1 (12B): u32 dropSetKey, u8 0, u8 kind, u32 strKey, u8 tail
                //   hasDropSet==0, hasInline==0 (8B): u8 kind, u32 strKey, u8 tail
                //   hasDropSet==0, hasInline==1 (63B): 55B inline drop entry + u8 kind, u32 strKey, u8 tail
                const bool hasDropSet = r.flag();
                if (hasDropSet && r.left == 11)
                {
                    const auto dropSetKey = r.read<uint32_t>();
                    r.take(1);
                    const auto grantKind = r.read<uint8_t>();
                    const auto strKey = r.read<uint32_t>();
                    r.take(1);
                    if (!r.ok || r.left) return false;
                    number(d, "Grant kind", grantKind);
                    link(d, "Grant dropset", "dropsetinfo", dropSetKey);
                    if (strKey && strKey != BlankString) link(d, "Use icon", "stringinfo", strKey);
                    return true;
                }
                if (!hasDropSet && r.left == 7)
                {
                    const bool hasInline = r.flag();
                    if (!hasInline)
                    {
                        const auto grantKind = r.read<uint8_t>();
                        const auto strKey = r.read<uint32_t>();
                        r.take(1);
                        if (!r.ok || r.left) return false;
                        number(d, "Grant kind", grantKind);
                        if (strKey && strKey != BlankString) link(d, "Use icon", "stringinfo", strKey);
                        return true;
                    }
                }
                if (!hasDropSet && r.left == 62)
                {
                    const bool hasInline = r.flag();
                    const auto* entry = hasInline ? r.take(55) : nullptr;
                    const auto grantKind = r.read<uint8_t>();
                    const auto strKey = r.read<uint32_t>();
                    r.take(1);
                    if (!entry || !r.ok || r.left) return false;
                    uint32_t targetKey = 0, repeatKey = 0;
                    uint16_t marker = 0;
                    std::memcpy(&targetKey, entry + 1, 4);
                    std::memcpy(&marker, entry + 49, 2);
                    std::memcpy(&repeatKey, entry + 51, 4);
                    if (entry[0] == 1 && marker == 0xFFFFu && repeatKey == targetKey)
                    {
                        const uint8_t dtype = entry[9];
                        if (dtype == 0) link(d, "Grant item", "iteminfo", targetKey);
                        else if (dtype == 4) link(d, "Grant knowledge", "knowledgeinfo", targetKey);
                        else if (dtype == 13) link(d, "Grant variable", "gameplayvariableinfo", targetKey);
                    }
                    number(d, "Grant kind", grantKind);
                    if (strKey && strKey != BlankString) link(d, "Use icon", "stringinfo", strKey);
                    return true;
                }
                return r.ok;
            }
            if (!conditions && variant == 8)
            {
                link(d, "Use skill", "skill", r.read<uint32_t>());
                r.take(5);
                return r.ok && !r.left;
            }
            if (conditions == 1 && variant == 1 && r.left == 21)
            {
                // Observed Inventory_Expansion_1..4 shape: final u16 is slot expansion count.
                const auto* tail = r.take(21);
                if (!tail || !r.ok) return false;
                uint16_t slots = 0;
                std::memcpy(&slots, tail + 19, 2);
                if (slots > 0 && slots <= 256) number(d, "Slot expansion", slots);
                return true;
            }
            return r.ok;
        }

        bool item(Reader& r, Detail& d)
        {
            const auto endurance = r.read<uint16_t>();
            const auto stack = r.read<int64_t>();
            r.take(3); // reward loot, recovery type, grime
            const bool dyeable = r.flag();
            const bool discardable = r.flag();
            r.take(20); // discardSingleCount through isExtractAbleItem
            const bool immediate = r.flag();
            const bool cap = r.flag();
            r.take(5);
            const auto type = r.read<uint8_t>();
            r.take(1); // knowledgeObtainType
            const auto tier = r.read<uint8_t>();
            r.take(3 + 4 + 4); // alert, charge, drop stat, mission and advice
            if (!r.ok) return false;

            d.refs.reserve(20);
            d.fields.reserve(16);
            number(d, "Tier", tier);
            number(d, "Stack limit", stack);
            number(d, "Apply stack cap", cap);
            number(d, "Max endurance", endurance);
            number(d, "Item type", type);
            number(d, "Dyeable", dyeable);
            number(d, "Discardable", discardable);
            number(d, "Use immediately", immediate);
            link(d, "NPC conversion", "iteminfo", r.read<uint32_t>());
            link(d, "Unpacked item", "iteminfo", r.read<uint32_t>());
            link(d, "Item effect", "effectinfo", r.read<uint32_t>());
            r.take(4); // brokenItemPrefixString
            link(d, "Equip type", "equiptypeinfo", r.read<uint32_t>());
            link(d, "Material match", "materialmatchinfo", r.read<uint32_t>());
            link(d, "Map icon", "stringinfo", r.read<uint32_t>());
            link(d, "Packed item", "iteminfo", r.read<uint32_t>());
            link(d, "Gimmick", "gimmickinfo", r.read<uint32_t>());
            link(d, "Destroy effect", "effectinfo", r.read<uint32_t>());
            link(d, "Extract drops", "dropsetinfo", r.read<uint32_t>());
            r.take(2); // minimumExtractEnchantLevel
            link(d, "Category", "categoryinfo", r.read<uint16_t>());
            r.take(4); // gimmickUnlockMessageLocalStringInfo
            link(d, "Knowledge", "knowledgeinfo", r.read<uint32_t>());
            r.take(4); // maxDropResultSubItemCount
            if (const auto hash = r.read<uint32_t>()) number(d, "Equip hash", hash);
            if (r.read<uint8_t>() != 18) return false; // only the empty defaultSubItem arm
            r.take(16); // discard offset, stage, material and cooldown group
            number(d, "Equipable level", r.read<uint32_t>());
            r.take(3 * 4); // maxChargedUseableCount[3]
            number(d, "Name token", r.localized());
            r.localized();
            if (r.flag()) r.localized();
            for (int i = 0; i < 4; ++i) r.text(); // memo, filter, sound and socket
            link(d, "Default texture", "stringinfo", r.read<uint32_t>());
            link(d, "Emoji texture", "stringinfo", r.read<uint32_t>());
            if (r.flag())
            {
                const auto slots = r.count(8, 16);
                for (uint32_t i = 0; i < slots; ++i)
                {
                    number(d, "Slot name key", r.read<uint32_t>());
                    const auto indices = r.count(1, 16);
                    for (uint32_t j = 0; j < indices; ++j) number(d, "Slot index", r.read<uint8_t>());
                }
            }
            if (r.flag()) r.take(4 * r.count(4, 256)); // item tags
            if (r.flag())
            {
                const auto uses = r.count(4);
                for (uint32_t i = 0; i < uses; ++i)
                    link(d, "Use", "itemuseinfo", r.read<uint32_t>());
            }
            const auto icons = r.count(14, 16);
            for (uint32_t i = 0; i < icons; ++i)
            {
                link(d, "Icon", "stringinfo", r.read<uint32_t>());
                link(d, "Highlight icon", "stringinfo", r.read<uint32_t>());
                r.flag();
                r.take(4 * r.count(4, 256)); // gimmick states
                r.flag();
            }
            if (r.flag())
            {
                const auto passives = r.count(4);
                for (uint32_t i = 0; i < passives; ++i)
                    link(d, "Equip passive", "skill", r.read<uint32_t>());
            }
            // Unparsed tail includes enchantment data and the forward group list.
            // Membership comes instead from the validated ItemGroupInfo members.
            return r.ok && r.left != 0;
        }

        const std::string* field(const Record& record, std::string_view label)
        {
            for (const auto& f : record.detail.fields)
                if (f.label == label) return &f.value;
            return nullptr;
        }
    }

    bool DecodeItem(std::string_view table, const uint8_t* bytes, size_t size, Record& record)
    {
        if (table != "iteminfo" && table != "itemgroupinfo" && table != "itemuseinfo" && table != "stringinfo")
            return false;
        auto fail = [&](const char* message) {
            record.detail = {};
            record.reason = message;
            return false;
        };
        if (!bytes || (record.bodySize && size != record.bodySize)) return fail("Invalid row span");
        Reader r{bytes, size};
        const auto key = table == "itemgroupinfo" ? r.read<uint16_t>() : r.read<uint32_t>();
        r.take(4); // staticInfoIndex is not the archive ordinal or an inventory ID
        r.flag(); // isBlocked
        if (!r.ok || key != record.key) return fail("Invalid prefix or key mismatch");

        Detail d;
        const char* reason = "";
        if (table == "iteminfo")
        {
            if (!item(r, d)) return fail("Malformed or unsupported item prefix");
            if (record.name.find('\0') == std::string::npos)
            {
                if (const auto* label = ResolveItemDisplayName(record.name.c_str()))
                {
                    d.localName = label;
                    d.fields.push_back({"Name source", "Trinity item_names (exact fallback)"});
                }
            }
            reason = "Partial: through equip passives; trailing item data not decoded";
        }
        else if (table == "itemgroupinfo")
        {
            if (!group(r, d)) return fail("Malformed item group");
        }
        else if (table == "itemuseinfo")
        {
            if (!usage(r, d)) return fail("Malformed or unsupported item use");
            reason = "Partial: use variant and nested count; not full behavior";
        }
        else
        {
            const auto buffer = r.text();
            if (!r.ok || r.left) return fail("Invalid StringInfo buffer");
            d.fields.push_back({"Buffer", std::string(buffer)});
        }
        record.detail = std::move(d);
        record.reason = reason;
        return true;
    }

    void ResolveItemDetails(const std::vector<Record>& records, Record& record)
    {
        // Inventory's order rule, applied only to unique, decoded DLC targets.
        uint16_t tab = UINT16_MAX, category = UINT16_MAX;
        const Record* root = nullptr;
        auto& d = record.detail;
        for (const auto& ref : d.refs)
        {
            if (ref.target >= records.size()) continue;
            const Record& target = records[ref.target];
            if (target.key != ref.key || target.status != Status::Decoded) continue;
            if (ref.table == "stringinfo" && ref.label == "Icon" && d.icon.empty())
            {
                if (const auto* value = field(target, "Buffer")) d.icon = *value;
            }
            if (ref.table != "itemgroupinfo" || ref.label != "Group member of") continue;
            const auto* value = field(target, "Order");
            if (!value || target.name.empty()) continue;
            uint16_t order = 0;
            const auto end = value->data() + value->size();
            const auto result = std::from_chars(value->data(), end, order);
            if (result.ec != std::errc{} || result.ptr != end || !order) continue;
            if (order <= 5 && order < tab) { root = &target; tab = order; d.tabGroup = ref.target; }
            if (order > 5 && order < category)
            {
                d.category = target.name;
                d.categoryGroup = ref.target;
                browse::CategoryLabel(d.categoryLabel, target.name, "iteminfo");
                category = order;
            }
        }
        if (root)
        {
            d.fields.push_back({"Tab", root->name});
            number(d, "Tab order", tab);
        }
    }
}
