#pragma once

#include "dlc_catalog.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace trinity::game::dlc::browse
{
    enum class Focus { Items, Vessels, Stations, Regions, Groups, Quests, Gauges };

    // Table membership is independent of the optional Priority heuristics.
    inline constexpr std::string_view DefinitionTables[] = {
        "iteminfo", "vehicleinfo", "characterinfo", "regioninfo", "questgroupinfo", "questinfo", "questgaugeinfo"
    };
    inline constexpr size_t DefinitionCount = sizeof(DefinitionTables) / sizeof(DefinitionTables[0]);
    inline bool ExactKey(std::string_view query, uint64_t& key)
    {
        if (query.size() < 2 || query.front() != '#') return false;
        const auto* first = query.data() + 1;
        const auto* last = query.data() + query.size();
        const auto result = std::from_chars(first, last, key);
        return result.ec == std::errc{} && result.ptr == last;
    }
    inline constexpr size_t DefinitionIndex(std::string_view name)
    {
        for (size_t i = 0; i < DefinitionCount; ++i)
            if (DefinitionTables[i] == name) return i;
        return DefinitionCount;
    }

    namespace detail
    {
        inline bool Equal(std::string_view a, std::string_view b)
        {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i)
                if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
            return true;
        }

        inline bool Sep(char c) { return c == '_' || c == '-' || c == ' ' || c == '.' || c == '/'; }
        inline bool Upper(char c) { return c >= 'A' && c <= 'Z'; }
        inline bool Lower(char c) { return c >= 'a' && c <= 'z'; }
        inline bool Digit(char c) { return c >= '0' && c <= '9'; }
        inline char Fold(char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

        template<class Match>
        inline bool Words(std::string_view s, Match match)
        {
            size_t start = 0;
            while (start < s.size())
            {
                while (start < s.size() && Sep(s[start])) ++start;
                if (start == s.size()) break;
                size_t end = start + 1;
                while (end < s.size() && !Sep(s[end]))
                {
                    if (Upper(s[end]) && (Lower(s[end - 1]) || Digit(s[end - 1]))) break;
                    if (Upper(s[end - 1]) && Upper(s[end]) && end + 1 < s.size() && Lower(s[end + 1])) break;
                    ++end;
                }
                if (match(s.substr(start, end - start))) return true;
                start = end;
            }
            return false;
        }

        inline bool Has(std::string_view s, std::string_view word)
        {
            if (Words(s, [word](std::string_view w) { return Equal(w, word); })) return true;
            // Authored CamelCase identifiers may encode a phrase as adjacent words
            // (GreatOcean, StoryDLC). Match the compact spelling at word boundaries.
            for (size_t start = 0; start < s.size(); ++start)
            {
                if (Sep(s[start]) || (start && !(Sep(s[start - 1]) ||
                    (Upper(s[start]) && (Lower(s[start - 1]) || Digit(s[start - 1])))))) continue;
                size_t i = start, j = 0;
                while (i < s.size() && j < word.size())
                {
                    if (Sep(s[i])) { ++i; continue; }
                    if (Fold(s[i]) != Fold(word[j])) break;
                    ++i; ++j;
                }
                if (j == word.size() && (i == s.size() || Sep(s[i]) ||
                    (Upper(s[i]) && (Lower(s[i - 1]) || Digit(s[i - 1]))))) return true;
            }
            return false;
        }

        inline bool Any(std::string_view s, std::initializer_list<std::string_view> words)
        {
            for (auto word : words) if (Has(s, word)) return true;
            return false;
        }

        template<class Match>
        inline bool NameMatch(const Record& r, Match match)
        {
            return match(r.name) || match(r.detail.localName);
        }

        inline bool Internal(std::string_view name)
        {
            return Any(name, {"internal", "debug", "test", "spawn", "sequencer", "developer"});
        }

        inline bool Maritime(std::string_view s)
        {
            return Any(s, {"ocean", "sea", "ship", "boat", "sail", "sailing", "maritime", "diving", "dive", "breath", "oxygen", "underwater", "island", "samora", "satyros", "razanui", "pier", "fleet", "crew", "shipwreck", "airpoket", "airpocket"});
        }

        inline bool HasDlcPrefix(std::string_view s)
        {
            if (s.size() < 3 || Fold(s[0]) != 'd' || Fold(s[1]) != 'l' || Fold(s[2]) != 'c') return false;
            size_t i = 3;
            while (i < s.size() && Digit(s[i])) ++i;
            return i == s.size() || Sep(s[i]);
        }

        inline bool ExpansionName(std::string_view s)
        {
            return HasDlcPrefix(s) || Any(s, {"dlc", "expansion", "howlinghill", "howling", "journey", "sunrise", "axiom", "trials", "greymane", "lukesrequest"});
        }

        inline bool ExpansionOrMaritime(std::string_view s)
        {
            return !Internal(s) && (ExpansionName(s) || Maritime(s));
        }

        inline bool HasTable(const Catalog& c, const Record& r, std::string_view wanted)
        {
            return r.table < c.tables.size() && c.tables[r.table].name == wanted;
        }

        inline bool Resolved(const Catalog& c, const Reference& ref, std::string_view table)
        {
            if (ref.table != table || ref.target >= c.records.size()) return false;
            const auto& target = c.records[ref.target];
            return target.key == ref.key && HasTable(c, target, table);
        }

        inline bool HasResolvedRef(const Catalog& c, const Record& r, std::string_view label, std::string_view table)
        {
            for (const auto& ref : r.detail.refs)
                if (ref.label == label && Resolved(c, ref, table)) return true;
            return false;
        }

        template<class Match>
        inline bool HasResolvedRefMatching(const Catalog& c, const Record& r, std::string_view label, std::string_view table, Match match)
        {
            for (const auto& ref : r.detail.refs)
            {
                if (ref.label != label || !Resolved(c, ref, table)) continue;
                if (NameMatch(c.records[ref.target], match)) return true;
            }
            return false;
        }

        inline bool HasResolvedMaritimeParent(const Catalog& c, const Record& r)
        {
            for (const auto& ref : r.detail.refs)
            {
                if (ref.label != "Parent region" || !Resolved(c, ref, "regioninfo")) continue;
                const auto& parent = c.records[ref.target];
                if (Maritime(parent.name)) return true;
            }
            return false;
        }

        inline std::string_view StripType(std::string_view s)
        {
            constexpr std::string_view prefixes[] = {
                "ItemGroupInfo_Tab_", "ItemGroupInfo_SubCategory_", "ItemGroupInfo_",
                "HousingGroup_Collection_", "HousingGroup_", "PlatformAchievement_",
                "DropSet_", "QuestGauge_", "Region_", "Quest_", "Vehicle_", "Item_"
            };
            for (auto prefix : prefixes) if (s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix) return s.substr(prefix.size());
            return s;
        }
    }

    inline void Humanize(std::string& out, std::string_view raw)
    {
        out.clear();
        raw = detail::StripType(raw);
        for (size_t i = 0; i < raw.size(); ++i)
        {
            const char c = raw[i];
            if (detail::Sep(c))
            {
                if (!out.empty() && out.back() != ' ') out.push_back(' ');
                continue;
            }
            if (i && !detail::Sep(raw[i - 1]))
            {
                const char prev = raw[i - 1];
                const bool lowerToUpper = detail::Upper(c) && (detail::Lower(prev) || detail::Digit(prev));
                const bool acronymToWord = detail::Upper(prev) && detail::Upper(c) && i + 1 < raw.size() && detail::Lower(raw[i + 1]);
                const bool letterToDigit = detail::Digit(c) && detail::Lower(prev);
                if ((lowerToUpper || acronymToWord || letterToDigit) && !out.empty() && out.back() != ' ') out.push_back(' ');
            }
            out.push_back(c);
        }
        while (!out.empty() && out.back() == ' ') out.pop_back();
    }

    inline void Display(std::string& out, const Record& record, std::string_view table)
    {
        if (!record.detail.localName.empty()) out = record.detail.localName;
        else if (record.name.empty()) out.clear();
        else Humanize(out, record.name);
        (void)table;
    }

    inline int Priority(const Catalog& catalog, const Record& record, Focus focus)
    {
        const auto table = [&]() -> std::string_view {
            return record.table < catalog.tables.size() ? catalog.tables[record.table].name : std::string_view{};
        }();
        const std::string_view name = record.name;
        switch (focus)
        {
        case Focus::Items:
            if (table != "iteminfo" || detail::NameMatch(record, detail::Internal)) return 0;
            if (detail::NameMatch(record, [](std::string_view s) { return detail::Any(s, {"diving", "breath", "oxygen", "underwater", "airpoket", "airpocket"}); })) return 1;
            if (detail::NameMatch(record, [](std::string_view s) { return detail::Any(s, {"ship", "boat", "sail", "sailing", "anchor", "fishing", "harpoon", "ocean", "sea", "island", "pier", "fleet", "crew", "maritime"}); })) return 2;
            if (detail::Maritime(record.detail.category)) return 3;
            return 0;
        case Focus::Vessels:
            if (table != "vehicleinfo") return 0;
            if (detail::NameMatch(record, [](std::string_view s) { return detail::Equal(s, "Ship"); })) return 1;
            if (detail::NameMatch(record, [](std::string_view s) { return detail::Equal(s, "Boat"); })) return 2;
            return detail::NameMatch(record, [](std::string_view s) { return detail::Maritime(s) && !detail::Any(s, {"wolf", "war", "machine"}); }) ? 3 : 0;
        case Focus::Stations:
            if (table != "characterinfo" || record.detail.category != "Ship stations" || !detail::HasResolvedRef(catalog, record, "Vehicle", "vehicleinfo")) return 0;
            return detail::NameMatch(record, [](std::string_view s) { return detail::Any(s, {"ship", "boat", "crew", "station"}); }) ? 1 : 2;
        case Focus::Regions:
            if (table != "regioninfo") return 0;
            if (detail::NameMatch(record, [](std::string_view s) { return detail::Has(s, "great") && detail::Has(s, "ocean"); })) return 1;
            if (detail::NameMatch(record, [](std::string_view s) { return detail::Has(s, "samora"); })) return 2;
            if (detail::NameMatch(record, [](std::string_view s) { return detail::Has(s, "satyros"); })) return 3;
            if (detail::NameMatch(record, [](std::string_view s) { return detail::Has(s, "razanui"); })) return 4;
            if (detail::NameMatch(record, detail::Maritime)) return 5;
            return detail::HasResolvedMaritimeParent(catalog, record) ? 5 : 0;
        case Focus::Groups:
            if (table != "questgroupinfo") return 0;
            if (detail::NameMatch(record, [](std::string_view s) { return detail::Any(s, {"ocean", "challengeocean"}) || (detail::Has(s, "story") && detail::Has(s, "dlc")); })) return 1;
            return detail::NameMatch(record, [](std::string_view s) { return detail::ExpansionName(s) && !detail::Internal(s); }) ? 2 : 0;
        case Focus::Quests:
            if (table != "questinfo" || detail::NameMatch(record, detail::Internal)) return 0;
            if (detail::HasResolvedRefMatching(catalog, record, "Quest group", "questgroupinfo", [](std::string_view s) { return detail::ExpansionOrMaritime(s); })) return 1;
            return detail::NameMatch(record, detail::ExpansionName) ? 2 : 0;
        case Focus::Gauges:
            if (table != "questgaugeinfo" || detail::NameMatch(record, detail::Internal)) return 0;
            if (detail::NameMatch(record, [](std::string_view s) { return detail::Any(s, {"ocean", "ship", "boat", "diving", "breath", "island", "pier", "satyros", "razanui", "samora"}); })) return 1;
            return detail::HasResolvedRefMatching(catalog, record, "Parent quest", "questinfo", [](std::string_view s) { return detail::ExpansionOrMaritime(s); }) ? 2 : 0;
        }
        return 0;
    }

    // --- Ordering and presentation -------------------------------------------
    // Natural order: ASCII case-folded, separator runs collapsed, digit runs
    // compared by value so "Station 2" sorts before "Station 10". Equality
    // means the same folded spelling; callers add a stable tie-break.
    inline int CompareNatural(std::string_view a, std::string_view b)
    {
        size_t i = 0, j = 0;
        for (;;)
        {
            while (i < a.size() && detail::Sep(a[i])) ++i;
            while (j < b.size() && detail::Sep(b[j])) ++j;
            const bool aEnd = i == a.size(), bEnd = j == b.size();
            if (aEnd || bEnd) return aEnd == bEnd ? 0 : (aEnd ? -1 : 1);

            if (detail::Digit(a[i]) && detail::Digit(b[j]))
            {
                size_t ae = i, be = j;
                while (ae < a.size() && detail::Digit(a[ae])) ++ae;
                while (be < b.size() && detail::Digit(b[be])) ++be;
                size_t as = i, bs = j;
                while (as + 1 < ae && a[as] == '0') ++as;
                while (bs + 1 < be && b[bs] == '0') ++bs;
                const size_t al = ae - as, bl = be - bs;
                if (al != bl) return al < bl ? -1 : 1;
                for (size_t k = 0; k < al; ++k)
                    if (a[as + k] != b[bs + k]) return a[as + k] < b[bs + k] ? -1 : 1;
                if (ae - i != be - j) return (ae - i) < (be - j) ? -1 : 1; // leading zeros
                i = ae;
                j = be;
                continue;
            }

            const auto fold = [](char c) {
                return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
            };
            const unsigned char ca = static_cast<unsigned char>(fold(a[i]));
            const unsigned char cb = static_cast<unsigned char>(fold(b[j]));
            if (ca != cb) return ca < cb ? -1 : 1;
            ++i;
            ++j;
        }
    }

    // Sort record ids by Display() label (CompareNatural), tie-break by authored
    // name and numeric key so page boundaries are deterministic.
    inline void SortByLabel(const std::vector<Record>& records, std::vector<uint32_t>& ids)
    {
        if (ids.size() < 2) return;
        struct Keyed
        {
            std::string label;
            uint32_t id = 0;
        };
        std::vector<Keyed> keyed;
        keyed.reserve(ids.size());
        for (uint32_t id : ids)
        {
            Keyed entry;
            entry.id = id;
            if (id < records.size()) Display(entry.label, records[id], {});
            keyed.push_back(std::move(entry));
        }
        std::sort(keyed.begin(), keyed.end(), [&records](const Keyed& l, const Keyed& r) {
            int cmp = CompareNatural(l.label, r.label);
            if (cmp) return cmp < 0;
            if (l.id >= records.size() || r.id >= records.size()) return l.id < r.id;
            const Record& a = records[l.id];
            const Record& b = records[r.id];
            cmp = CompareNatural(a.name, b.name);
            if (cmp) return cmp < 0;
            if (a.name != b.name) return a.name < b.name;
            if (a.key != b.key) return a.key < b.key;
            return l.id < r.id;
        });
        for (size_t k = 0; k < keyed.size(); ++k) ids[k] = keyed[k].id;
    }

    // Human group/category label. The engine's authored group path never
    // reaches the list: tabs drop their marker, and a sub-category splits off
    // its Player/NPC audience so the path reads as two parts.
    inline void CategoryLabel(std::string& out, std::string_view raw, std::string_view table)
    {
        out.clear();
        if (raw.empty()) return;
        std::string_view s = raw;
        constexpr std::string_view prefixed = "ItemGroupInfo_";
        constexpr std::string_view plain = "ItemGroup_";
        if (s.substr(0, prefixed.size()) == prefixed) s.remove_prefix(prefixed.size());
        else if (s.substr(0, plain.size()) == plain) s.remove_prefix(plain.size());

        if (s.substr(0, 4) == "Tab_")
        {
            Humanize(out, s.substr(4));
            return;
        }
        if (s.substr(0, 12) == "SubCategory_")
        {
            s.remove_prefix(12);
            size_t cut = std::string_view::npos;
            for (std::string_view marker : {"_Player_", "_NPC_"})
            {
                const size_t at = s.find(marker);
                if (at != std::string_view::npos && (cut == std::string_view::npos || at < cut)) cut = at;
            }
            if (cut != std::string_view::npos)
            {
                std::string left, right;
                Humanize(left, s.substr(0, cut));
                Humanize(right, s.substr(cut + 1)); // keep the audience word on the right
                out = std::move(left);
                out += " - ";
                out += right;
                return;
            }
        }
        // Table-specific human categories ("Ship stations", "Region type 3")
        // are already plain text and pass through unchanged.
        (void)table;
        Humanize(out, raw);
    }

    // Row label: the human display spelling, never the "#key" prefix.
    inline void RowLabel(std::string& out, const Catalog& catalog, const Record& record,
                         std::string_view table)
    {
        (void)catalog;
        Display(out, record, table);
        if (out.empty() && !record.name.empty()) Humanize(out, record.name);
    }

    // Sprite name owned by the catalog, or nullptr. Prefers the record's own
    // decoded icon, then its resolved StringInfo references by label rank.
    inline const char* IconName(const Catalog& catalog, const Record& record)
    {
        if (!record.detail.icon.empty()) return record.detail.icon.c_str();
        int best = 4;
        const char* sprite = nullptr;
        for (const auto& ref : record.detail.refs)
        {
            if (ref.table != "stringinfo" || !detail::Resolved(catalog, ref, "stringinfo")) continue;
            int rank = 4;
            if (ref.label == "Icon") rank = 0;
            else if (ref.label == "Group icon") rank = 1;
            else if (ref.label == "Map icon") rank = 2;
            else if (ref.label.size() > 5 &&
                     ref.label.compare(ref.label.size() - 5, 5, " icon") == 0)
            {
                const auto has = [&ref](std::string_view token) {
                    return ref.label.find(token) != std::string::npos;
                };
                if (has("check") || has("Check") || has("highlight") || has("Highlight") ||
                    has("background") || has("Background")) continue;
                rank = 3;
            }
            else continue;
            if (rank >= best) continue;
            const auto& target = catalog.records[ref.target];
            for (const auto& field : target.detail.fields)
            {
                if (field.label != "Buffer" || field.value.empty()) continue;
                sprite = field.value.c_str();
                best = rank;
                break;
            }
        }
        return sprite;
    }
}
