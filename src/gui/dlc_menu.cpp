#include "dlc_menu.h"
#include "framework.h"
#include "widgets.h"
#include "ui_internal.h"
#include "../core/localization.h"
#include "../core/version_detect.h"
#include "../game/dlc_catalog.h"
#include "../game/dlc_browse.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string_view>

namespace trinity::gui
{
namespace
{
    namespace dlc = game::dlc;
    using namespace dlc;
    using Text = std::string_view;
    using Clock = std::chrono::steady_clock;
    constexpr size_t PageSize = 48;

    const char* StatusName(Status s)
    {
        switch (s)
        {
        case Status::Indexed: return LOC("Indexed");
        case Status::Header: return LOC("Header");
        case Status::Decoded: return LOC("Decoded");
        case Status::Opaque: return LOC("Opaque");
        case Status::Unsupported: return LOC("Unsupported");
        case Status::Encrypted: return LOC("Encrypted");
        }
        return LOC("Unknown");
    }

    // Trim only presentation copies. Every byte of a long source value is
    // available in successive descriptions on its detail page.
    size_t Prefix(Text text, size_t limit)
    {
        if (text.size() <= limit) return text.size();
        while (limit && (text[limit] & 0xc0) == 0x80) --limit;
        return limit;
    }

    template<size_t N> void Short(char (&out)[N], Text text)
    {
        const bool trim = text.size() >= N;
        const size_t n = trim ? Prefix(text, N - 4) : text.size();
        if (n) memcpy(out, text.data(), n);
        memcpy(out + n, trim ? "..." : "", trim ? 4 : 1);
    }

    void Info(const char* label, Text value, const char* hint = nullptr)
    {
        char part[121];
        do
        {
            const size_t n = Prefix(value, sizeof(part) - 1);
            if (n) memcpy(part, value.data(), n);
            part[n] = 0;
            value.remove_prefix(n);
            ui::InfoRow(label, part, hint && value.empty() ? hint : part);
            label = LOC("Continued");
            hint = nullptr;
        } while (!value.empty());
    }

    // Decoder metadata arrives as text. Match only its complete, bounded forms;
    // translated fragments are data, never format strings or lookup identities.
    using Caption = char[224];

    bool Decimal(Text text, unsigned minimum, unsigned maximum)
    {
        if (text.empty() || text.size() > 9) return false;
        unsigned n = 0;
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, n);
        return result.ec == std::errc{} && result.ptr == end && n >= minimum && n <= maximum;
    }

    const char* IndexedLabel(const std::string& label, Caption& out, bool* flags = nullptr)
    {
        const Text text = label;
        const bool station = text.substr(0, 8) == "Station ";
        const bool seat = text.substr(0, 5) == "Seat ";
        if (!station && !seat && text.substr(0, 11) != "Attachment ") return LOC(label.c_str());

        const size_t start = text.find(' ') + 1;
        const size_t split = text.find(' ', start);
        // Static captions such as Seat configs are ordinary localization keys.
        if (split == Text::npos) return LOC(label.c_str());
        const Text index = text.substr(start, split - start);
        if (!Decimal(index, station ? 1 : 0, station ? 32 : seat ? 15 : 1)) return label.c_str();
        const Text part = text.substr(split + 1);
        const char* suffix = nullptr;
        if (!station)
        {
            if (part != "A" && part != "B") return label.c_str();
            suffix = part.data();
        }
        else if (part == "key") suffix = LOC("Numeric key");
        else if (part == "socket") suffix = LOC("Socket prefix");
        else if (part == "members") suffix = LOC("Members");
        else if (part == "flags") { suffix = LOC("Flags"); if (flags) *flags = true; }
        else if (part == "skill") suffix = LOC("Skill");
        else if (part == "knowledge") suffix = LOC("Knowledge");
        else if (part == "icon") suffix = LOC("Icon");
        else if (part == "background") suffix = LOC("Background");
        else if (part == "check icon") suffix = LOC("Check icon");
        else return label.c_str();

        const char* prefix = station ? LOC("Station") : seat ? LOC("Seat") : LOC("Attachment");
        const int n = snprintf(out, sizeof(out), "%s %.*s %s", prefix, int(index.size()), index.data(), suffix);
        return n >= 0 && size_t(n) < sizeof(out) ? out : label.c_str();
    }

    const char* StationFlags(const std::string& value, Caption& out)
    {
        Text remaining = value;
        auto bit = [&](Text prefix, char& result) {
            if (remaining.size() <= prefix.size() || remaining.substr(0, prefix.size()) != prefix) return false;
            result = remaining[prefix.size()];
            remaining.remove_prefix(prefix.size() + 1);
            return result == '0' || result == '1';
        };
        char base, spawn, required;
        if (!bit("Default=", base) || !bit(" Spawn=", spawn) || !bit(" Required=", required) || !remaining.empty())
            return value.c_str();
        const int n = snprintf(out, sizeof(out), "%s=%c %s=%c %s=%c", LOC("Default"), base,
                               LOC("Spawn"), spawn, LOC("Required"), required);
        return n >= 0 && size_t(n) < sizeof(out) ? out : value.c_str();
    }

    // Item categories are authored group names, even when they look like a type.
    const char* Category(Text table, const std::string& category, Caption& out)
    {
        if (table == "characterinfo" && category == "Ship stations") return LOC("Ship stations");
        const char* key = table == "regioninfo" ? "Region type" : table == "questinfo" ? "Quest category" :
                          table == "questgroupinfo" ? "Quest type" : table == "questgaugeinfo" ? "Gauge type" : nullptr;
        if (key)
        {
            const size_t split = category.rfind(' ');
            if (split != Text::npos && Text(category).substr(0, split) == key &&
                Decimal(Text(category).substr(split + 1), 0, 255))
            {
                const int n = snprintf(out, sizeof(out), "%s %s", LOC(key), category.c_str() + split + 1);
                if (n >= 0 && size_t(n) < sizeof(out)) return out;
            }
        }
        return category.c_str();
    }

    bool BooleanField(Text table, Text label)
    {
        if (table == "regioninfo") return label == "Town" || label == "Wild" || label == "Non-play zone" ||
                                          label == "Map disabled" || label == "Road pathfinding";
        if (table == "questgroupinfo") return label == "Give up disabled" || label == "Developer" ||
                                              label == "Completable" || label == "Auto save";
        return table == "questinfo" && (label == "New Game Plus" || label == "Repeatable" || label == "Continuous mission");
    }

    void ShowField(Text table, const Field& field)
    {
        Caption caption, flags;
        bool stationFlags = false;
        const char* label = IndexedLabel(field.label, caption, &stationFlags);
        const char* value = field.value.c_str();
        if (stationFlags && table == "characterinfo") value = StationFlags(field.value, flags);
        else if ((table == "questinfo" && field.label == "Decode limit") ||
                 (table == "iteminfo" && field.label == "Name source") ||
                 ((field.value == "Yes" || field.value == "No") && BooleanField(table, field.label)))
            value = LOC(value);
        Info(label, value);
    }

    void ShowIssue(const char* label, const std::string& issue)
    {
        const size_t split = issue.rfind(' ');
        if (split != Text::npos && Decimal(Text(issue).substr(split + 1), 0, 999999999))
        {
            const Text prefix = Text(issue).substr(0, split);
            const char* key = prefix == "Invalid DLC chunk:" ? LOC("Invalid DLC chunk") :
                              prefix == "Missing PAMT:" ? LOC("Missing PAMT") :
                              prefix == "Unreadable or malformed PAMT in chunk" ? LOC("Unreadable or malformed PAMT in chunk") : nullptr;
            if (key)
            {
                Caption out;
                const int n = snprintf(out, sizeof(out), "%s%s %s", key, prefix.back() == ':' ? ":" : "", issue.c_str() + split + 1);
                Info(label, n >= 0 && size_t(n) < sizeof(out) ? out : issue.c_str());
                return;
            }
        }
        Info(label, LOC(issue.c_str()));
    }

    void Number(const char* label, uint64_t number, const char* hint = nullptr)
    {
        char buf[32];
        *std::to_chars(buf, buf + sizeof(buf), number).ptr = 0;
        ui::InfoRow(label, buf, hint);
    }

    void Ratio(const char* label, size_t n, size_t total, const char* hint = nullptr)
    {
        char buf[56];
        snprintf(buf, sizeof(buf), "%zu / %zu", n, total);
        ui::InfoRow(label, buf, hint);
    }

    void Readability(Status status, const std::string& reason)
    {
        ui::InfoRow(LOC("Readability"), StatusName(status),
            status == Status::Decoded ? LOC("Only verified fields are shown. Missing fields may not have been decoded.") :
            LOC("Index and header metadata do not establish the contents of a payload."));
        if (!reason.empty()) Info(LOC("Reason"), LOC(reason.c_str()));
    }

    // Public reference only, independent of the local catalog.
    // https://crimsondesert.pearlabyss.com/en-US/News/Notice/Detail?_boardNo=140
    void ExpansionGuide()
    {
        ui::ListJump();
        ui::InfoRow(LOC("Ocean quest"), "A Wider World",
            LOC("Complete Howling Hill and expand the Greymane camp. No exact camp level is listed in the patch notes."));
        ui::InfoRow(LOC("Get a ship"), LOC("Dispatch or buy"),
            LOC("Build a ship on a dispatch mission or buy one from a fleetmaster."));
        ui::InfoRow(LOC("Diving & breath"), LOC("Diving suit"),
            LOC("Refine your diving suit to stay underwater longer. Some foods temporarily restore breath."));
        ui::InfoRow(LOC("Housing"), "Luke's Request",
            LOC("Set up camp at Howling Hill, then complete Luke's Request under Grounds of the Sunrise."));
        ui::InfoRow(LOC("Character quests"), LOC("After Journey's End"),
            LOC("After Journey's End, open the Journal for separate quests for Kliff, Oongka and Damiane."));
        ui::InfoRow("Garden of Trials", LOC("After Journey's End"),
            LOC("After Journey's End, find ten groups of trials near the Axiom Archive Abyss."));
        ui::InfoRow(LOC("Patch notes"), "Pearl Abyss 2.04.00",
            LOC("Reference only. This guide does not check DLC ownership, activation or save progress."));
    }

    void Origin()
    {
        ui::InfoRow(LOC("Dataset"), "dlc_01", LOC("Files on disk do not establish ownership or activation."));
        ui::InfoRow(LOC("Base override"), LOC("Unknown"), LOC("A DLC entry may also exist in the base game. Precedence is unknown."));
        ui::InfoRow(LOC("Loaded state"), LOC("Not inspected"));
    }

    const char* TableName(const Catalog& c, const Record& r)
    {
        return r.table < c.tables.size() && !c.tables[r.table].name.empty() ? c.tables[r.table].name.c_str() : LOC("Unknown table");
    }

    const char* FieldValue(const Record& r, Text key)
    {
        for (const auto& f : r.detail.fields) if (f.label == key) return f.value.c_str();
        return "";
    }

    bool Resolved(const Catalog& c, const Reference& ref)
    {
        if (ref.target >= c.records.size()) return false;
        const auto& r = c.records[ref.target];
        return r.key == ref.key && r.table < c.tables.size() && c.tables[r.table].name == ref.table;
    }

    bool IsCrew(const Catalog& c, const Record& r)
    {
        if (r.detail.category != "Ship stations" || Text(TableName(c, r)) != "characterinfo" || r.status != Status::Decoded)
            return false;
        return std::any_of(r.detail.refs.begin(), r.detail.refs.end(), [&](const Reference& ref) {
            return ref.label == "Vehicle" && Resolved(c, ref);
        });
    }

    bool HasQuestGroup(const Catalog& c, const Record& r)
    {
        return std::any_of(r.detail.refs.begin(), r.detail.refs.end(), [&](const Reference& ref) {
            return ref.label == "Quest group" && ref.table == "questgroupinfo" && Resolved(c, ref);
        });
    }

    enum class View { Search, Records, Tables, Files, Items, Ships, Ocean, Quests, Diving, Durability, Sailing, Cannon, Rows, Links, Incoming };
    constexpr size_t FocusCount = browse::DefinitionCount;
    constexpr size_t PriorityCount = 5;
    constexpr game::dlc::browse::Focus kFocuses[] = {
        game::dlc::browse::Focus::Items, game::dlc::browse::Focus::Vessels,
        game::dlc::browse::Focus::Stations, game::dlc::browse::Focus::Regions,
        game::dlc::browse::Focus::Groups, game::dlc::browse::Focus::Quests,
        game::dlc::browse::Focus::Gauges
    };
    enum class Kind { Record, Table, File, Link };
    struct Hit { Kind kind; uint32_t id; };
    enum class Screen { Results, Record, Technical, File, Table, Issues };
    struct Topic { const char* title; View view; };

    Topic Mechanic(size_t i)
    {
        switch (i)
        {
        case 0: return { LOC("Diving & breath"), View::Diving };
        case 1: return { LOC("Ship durability"), View::Durability };
        case 2: return { LOC("Sailing"), View::Sailing };
        default: return { LOC("Cannon upgrades"), View::Cannon };
        }
    }

    void Fold(std::string& out, Text s)
    {
        out.assign(s.data(), s.size());
        for (char& ch : out) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    }

    // These are name searches, not stat or actor classifications.
    unsigned Topics(Text name)
    {
        const auto has = [name](Text token) { return name.find(token) != Text::npos; };
        unsigned bits = 0;
        if (has("diving") || has("dive") || has("breath") || has("oxygen") || has("airpoket") || has("airpocket")) bits |= 1;
        if ((has("ship") || has("boat")) && (has("durability") || has("endurance") || has("repair"))) bits |= 2;
        if (has("sail")) bits |= 4;
        if (has("cannon") && (has("upgrade") || has("enhance") || has("reinforce") || has("improve"))) bits |= 8;
        return bits;
    }

    struct Budget
    {
        Clock::time_point end = Clock::now() + std::chrono::microseconds(1350);
        unsigned steps = 0;
        bool More() { return ++steps <= 8192 && ((steps & 31) || Clock::now() < end); }
    };

    struct Incoming
    {
        std::vector<uint32_t> sources;
        size_t crew = 0;
    };

    // One pass per published generation. No second name/file index. Incoming
    // edges store a source once, not once per occurrence in the same record.
    struct Summary
    {
        size_t cursor = 0, edge = 0;
        std::array<size_t, 6> files{}, records{}, tables{};
        std::array<size_t, 4> topics{};
        std::map<uint32_t, Incoming> links;
        std::map<Text, size_t> categories, tabs;
        // Collect only relevant spans during budgeted indexing, in source order.
        struct DefinitionSpan { size_t index; uint32_t first, count; };
        std::vector<DefinitionSpan> definitions;
        // Borrow the immutable catalog strings. Choice zero never restricts membership.
        std::vector<const char*> categoryChoices{nullptr}, tabChoices{nullptr, nullptr};
        bool choicesPrepared = false;
        std::array<std::array<std::vector<uint32_t>, PriorityCount>, FocusCount> focused;
        size_t equipment = 0;
        std::string scratch;

        static size_t Total(const Catalog& c) { return c.records.size() + c.tables.size() + c.files.size(); }
        bool Ready(const Catalog& c) const { return cursor == Total(c); }

        void PrepareChoices()
        {
            if (!equipment) tabChoices.erase(tabChoices.begin() + 1);
            choicesPrepared = true;
        }

        void AddNames(Text name, Text local = {})
        {
            Fold(scratch, name);
            unsigned bits = Topics(scratch);
            if (!local.empty()) { Fold(scratch, local); bits |= Topics(scratch); }
            for (size_t i = 0; i < topics.size(); ++i) if (bits & (1u << i)) ++topics[i];
        }

        void Advance(const Catalog& c, Budget& budget)
        {
            while (!Ready(c) && budget.More())
            {
                if (cursor < c.records.size())
                {
                    const auto& r = c.records[cursor];
                    if (edge < r.detail.refs.size())
                    {
                        const auto& ref = r.detail.refs[edge++];
                        if (!Resolved(c, ref) || ref.label == "Group member of") continue;
                        // ItemGroupInfo.Member already has a navigable reverse edge.
                        if (ref.label == "Member" && ref.table == "iteminfo" && Text(TableName(c, r)) == "itemgroupinfo")
                        {
                            const auto& refs = c.records[ref.target].detail.refs;
                            if (std::any_of(refs.begin(), refs.end(), [&](const Reference& back) {
                                return back.target == cursor && back.label == "Group member of";
                            })) continue;
                        }
                        auto& in = links[ref.target];
                        if (in.sources.empty() || in.sources.back() != cursor)
                        {
                            in.sources.push_back(static_cast<uint32_t>(cursor));
                            if (IsCrew(c, r)) ++in.crew;
                        }
                        continue;
                    }
                    edge = 0;
                    ++records[static_cast<size_t>(r.status)];
                    const Text table = TableName(c, r);
                    const size_t focus = browse::DefinitionIndex(table);
                    if (focus < FocusCount)
                    {
                        int priority = game::dlc::browse::Priority(c, r, kFocuses[focus]);
                        if (focus == 1 && priority > 0)
                        {
                            if (game::dlc::browse::detail::NameMatch(r, [](std::string_view s) {
                                return game::dlc::browse::detail::Has(s, "ship"); })) priority = 1;
                            else if (game::dlc::browse::detail::NameMatch(r, [](std::string_view s) {
                                return game::dlc::browse::detail::Has(s, "boat"); })) priority = 2;
                        }
                        if (priority > 0 && priority <= static_cast<int>(PriorityCount) &&
                            (focus != 2 || IsCrew(c, r)) &&
                            (focus != 5 || (r.status == Status::Decoded && HasQuestGroup(c, r))))
                            focused[focus][static_cast<size_t>(priority - 1)].push_back(static_cast<uint32_t>(cursor));
                    }
                    if (table == "iteminfo")
                    {
                        const auto& cat = r.detail.category;
                        if (!cat.empty() && !categories[cat]++) categoryChoices.push_back(cat.c_str());
                        if (Text(FieldValue(r, "Tab order")) == "1") ++equipment;
                        const char* tab = FieldValue(r, "Tab");
                        if (*tab && !tabs[tab]++) tabChoices.push_back(tab);
                    }
                    AddNames(r.name, r.detail.localName);
                }
                else if (cursor < c.records.size() + c.tables.size())
                {
                    const auto& t = c.tables[cursor - c.records.size()];
                    ++tables[static_cast<size_t>(t.status)];
                    const size_t index = browse::DefinitionIndex(t.name);
                    if (index < FocusCount && t.count && t.first <= c.records.size() && t.count <= c.records.size() - t.first)
                        definitions.push_back({index, t.first, t.count});
                }
                else
                {
                    const auto& f = c.files[cursor - c.records.size() - c.tables.size()];
                    ++files[static_cast<size_t>(f.status)];
                }
                ++cursor;
            }
        }
    };

    // One source-position bookmark per result page. Revisit a page from its
    // first hit; never clone the index or rescan earlier pages to go Back.
    struct Results
    {
        View view = View::Search;
        char query[48]{};
        uint64_t exactKey = 0;
        bool keyOnly = false;
        int kind = 0, status = 0, category = 0, tab = 0;
        std::string needle, scratch, display;
        std::vector<size_t> starts;
        size_t cursor = 0, found = 0, filled = 0;
        int page = 1;
        Hit hits[PageSize]{};
        bool complete = false;

        void Reset()
        {
            Fold(needle, query);
            keyOnly = (view != View::Tables && view != View::Files && !(view == View::Search && kind >= 2)) &&
                browse::ExactKey(needle, exactKey);
            starts.clear();
            incoming = nullptr;
            replay = replayRange = targetCount = 0;
            cursor = found = filled = 0;
            page = 1;
            complete = false;
        }

        bool Contains(Text s)
        {
            if (needle.empty()) return true;
            if (s.size() < needle.size()) return false;
            Fold(scratch, s);
            return scratch.find(needle) != Text::npos;
        }

        bool Key(uint64_t key) const
        {
            char digits[20];
            auto end = std::to_chars(digits, digits + sizeof(digits), key).ptr;
            return Text(digits, end - digits) == needle;
        }

        bool TopicMatch(Text name, Text local = {})
        {
            if (view < View::Diving || view > View::Cannon) return true;
            const unsigned mask = 1u << (int(view) - int(View::Diving));
            Fold(scratch, name);
            if (Topics(scratch) & mask) return true;
            if (local.empty()) return false;
            Fold(scratch, local);
            return (Topics(scratch) & mask) != 0;
        }

        bool Match(const Catalog& c, const Summary& summary, Hit h, uint32_t owner)
        {
            if (h.kind == Kind::Link)
            {
                if (needle.empty()) return true;
                const auto& ref = c.records[owner].detail.refs[h.id];
                if (keyOnly) return ref.key == exactKey;
                if (Contains(ref.label) || Contains(ref.table) || Key(ref.key) || Contains(ref.baseName)) return true;
                Caption caption;
                if (Contains(IndexedLabel(ref.label, caption))) return true;
                if (!Resolved(c, ref)) return false;
                const auto& to = c.records[ref.target];
                return Contains(to.name) || Contains(to.detail.localName) || Contains(FieldValue(to, "Buffer"));
            }
            if (h.kind == Kind::File)
            {
                const auto& f = c.files[h.id];
                if (status && status != 1 + int(f.status)) return false;
                if (needle.empty()) return true;
                return Contains(f.path);
            }
            if (h.kind == Kind::Table)
            {
                const auto& t = c.tables[h.id];
                return (!status || status == 1 + int(t.status)) && TopicMatch(t.name) && Contains(t.name);
            }
            const auto& r = c.records[h.id];
            if (status && status != 1 + int(r.status)) return false;
            const Text table = TableName(c, r);
            if (view == View::Incoming && kind && !IsCrew(c, r)) return false;
            if (view == View::Items)
            {
                if (category > 0 && (size_t(category) >= summary.categoryChoices.size() ||
                    r.detail.category != summary.categoryChoices[category])) return false;
                if (tab > 0)
                {
                    if (size_t(tab) >= summary.tabChoices.size()) return false;
                    if (summary.equipment && tab == 1)
                    {
                        if (Text(FieldValue(r, "Tab order")) != "1") return false;
                    }
                    else if (Text(FieldValue(r, "Tab")) != summary.tabChoices[tab]) return false;
                }
            }
            if (!TopicMatch(r.name, r.detail.localName)) return false;
            if (keyOnly) return r.key == exactKey;
            if (needle.empty()) return true;
            game::dlc::browse::Display(display, r, table);
            if (Contains(display) || Contains(r.name) || Contains(r.detail.localName)) return true;
            if (Key(r.key) || Contains(table)) return true;
            const auto& cat = r.detail.category;
            if (!cat.empty())
            {
                if (Contains(cat)) return true;
                browse::Humanize(display, cat);
                if (Contains(display)) return true;
                Caption caption;
                const char* translated = Category(table, cat, caption);
                if (translated != cat.c_str() && Contains(translated)) return true;
            }
            return table == "stringinfo" && Contains(FieldValue(r, "Buffer"));
        }

        struct Range { Kind type; size_t first, end; const std::vector<uint32_t>* ids = nullptr; };
        std::vector<Range> ranges;
        size_t range = 0, total = 0;
        const Incoming* incoming = nullptr;

        void Source(const Catalog& c, const Summary& s, uint32_t owner)
        {
            Reset();
            ranges.clear();
            range = total = 0;
            auto add = [&](Kind type, size_t start, size_t n) {
                if (n) ranges.push_back({type, start, total += n, nullptr});
            };
            auto addIds = [&](const std::vector<uint32_t>& ids) {
                if (!ids.empty()) ranges.push_back({Kind::Record, 0, total += ids.size(), &ids});
            };
            auto focusedRows = [&](size_t focus) {
                for (const auto& bucket : s.focused[focus]) addIds(bucket);
            };
            auto rows = [&](const Table& t) {
                if (t.first <= c.records.size() && t.count <= c.records.size() - t.first) add(Kind::Record, t.first, t.count);
            };
            switch (view)
            {
            case View::Records: add(Kind::Record, 0, c.records.size()); break;
            case View::Links: add(Kind::Link, 0, c.records[owner].detail.refs.size()); break;
            case View::Incoming:
                incoming = &s.links.at(owner);
                add(Kind::Record, 0, incoming->sources.size());
                break;
            case View::Rows: rows(c.tables[owner]); break;
            case View::Files: add(Kind::File, 0, c.files.size()); break;
            case View::Tables: add(Kind::Table, 0, c.tables.size()); break;
            case View::Items: case View::Ships: case View::Ocean: case View::Quests:
            {
                // Only explicit topic choices use ranked IDs. Full views concatenate
                // every matching table range, including repeated tables and keys.
                if (view == View::Items && kind == 1) { focusedRows(0); break; }
                if (view == View::Ocean && kind == 1) { focusedRows(3); break; }
                if (view == View::Ships && kind >= 3 && kind <= 4) { focusedRows(kind - 2); break; }
                if (view == View::Quests && kind >= 4 && kind <= 6) { focusedRows(kind); break; }
                for (const auto& t : s.definitions)
                {
                    const size_t index = t.index;
                    if (view == View::Items && index != 0) continue;
                    if (view == View::Ships && (index < 1 || index > 2 || (kind && index != size_t(kind)))) continue;
                    if (view == View::Ocean && index != 3) continue;
                    if (view == View::Quests && (index < 4 || (kind && index != size_t(kind + 3)))) continue;
                    add(Kind::Record, t.first, t.count);
                }
                break;
            }
            case View::Diving: case View::Durability: case View::Sailing: case View::Cannon:
                add(Kind::Record, 0, c.records.size());
                break;
            default:
                if (!kind || kind == 1) add(Kind::Record, 0, c.records.size());
                if (!keyOnly && (!kind || kind == 2)) add(Kind::Table, 0, c.tables.size());
                if (!keyOnly && (!kind || kind == 3)) add(Kind::File, 0, c.files.size());
            }
        }

        void Advance(const Catalog& c, const Summary& s, uint32_t owner, Budget& budget)
        {
            if (complete) return;
            while (cursor < total && budget.More())
            {
                while (cursor >= ranges[range].end) ++range;
                const auto& span = ranges[range];
                const size_t pos = span.first + cursor - (range ? ranges[range - 1].end : 0);
                Hit hit{span.type, incoming ? incoming->sources[pos] : span.ids ? (*span.ids)[pos] : static_cast<uint32_t>(pos)};
                ++cursor;
                if (!Match(c, s, hit, owner)) continue;
                if (found % PageSize == 0) starts.push_back(cursor - 1);
                ++found;
                if (filled < PageSize) hits[filled++] = hit;
            }
            complete = cursor == total;
        }

        size_t replay = 0, replayRange = 0, targetCount = 0;
        void SetPage()
        {
            replay = starts[page - 1];
            replayRange = filled = 0;
            targetCount = std::min(PageSize, found - (page - 1) * PageSize);
        }

        void FillPage(const Catalog& c, const Summary& s, uint32_t owner, Budget& budget)
        {
            while (filled < targetCount && replay < total && budget.More())
            {
                while (replay >= ranges[replayRange].end) ++replayRange;
                const auto& span = ranges[replayRange];
                const size_t pos = span.first + replay - (replayRange ? ranges[replayRange - 1].end : 0);
                Hit hit{span.type, incoming ? incoming->sources[pos] : span.ids ? (*span.ids)[pos] : static_cast<uint32_t>(pos)};
                ++replay;
                if (Match(c, s, hit, owner)) hits[filled++] = hit;
            }
        }
    };

    struct Page
    {
        Screen screen;
        uint32_t owner;
        Results list;
        char id[32]{}, title[48]{};
        int fieldPage = 1;
        bool fresh = true;
        Page(Screen type, uint32_t object) : screen(type), owner(object) {}
    };

    void ResetSelection()
    {
        auto& ms = ui::CurMS();
        ms.selected = ms.scroll = 0;
        ms.animY = -1;
    }

    bool Pager(int& page, size_t pages)
    {
        if (pages <= 1) return false;
        char title[96];
        snprintf(title, sizeof(title), "%s  /  %zu", LOC("Page"), pages);
        const int previous = page;
        ui::IntOption(title, &page, 1, static_cast<int>(pages), 1, 1, LOC("Select a page or type its number."));
        return page != previous;
    }

    struct Browser
    {
        Loader loader;
        bool started = false, failed = false, refresh = false;
        uint64_t generation = 0;
        std::string displayScratch;
        Summary summary;
        std::deque<Page> trail;
        const Catalog* data = nullptr;

        void Invalidate()
        {
            trail.clear();
            summary = {};
            data = nullptr;
        }

        void Start()
        {
            started = true;
            refresh = false;
            Invalidate();
            std::wstring exe(32768, L'\0');
            const DWORD n = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
            failed = !n || n >= exe.size();
            if (failed) return;
            exe.resize(n);
            auto root = std::filesystem::path(exe).parent_path();
            if (!_wcsicmp(root.filename().c_str(), L"bin64")) root = root.parent_path();
            loader.Start(root, core::GetGameVersion().revision);
            generation = loader.Generation();
        }

        // Depth, not object ID, owns framework selection. A cycle A -> B -> A
        // therefore has three independent selections and normal Back behavior.
        void Open(const char* label, const char* desc, Screen type, uint32_t owner = None,
                  View view = View::Search, const char* icon = nullptr, const char* title = nullptr)
        {
            if (trail.size() >= 12)
            {
                ui::InfoRow(label, LOC("Navigation limit"), LOC("Go back to follow another reference."));
                return;
            }
            char id[32];
            snprintf(id, sizeof(id), "dlc_page_%zu", trail.size() + 1);
            char caption[92], hint[244];
            Short(caption, label);
            Short(hint, desc ? desc : label);
            if (!ui::SubmenuItem(caption, icon, id, hint)) return;
            auto& child = trail.emplace_back(type, owner);
            child.list.view = view;
            Short(child.id, id);
            Short(child.title, title ? title : caption);
            ui::ResetMenu(child.id);
        }

        void Browse(const char* label, const char* hint, View view, uint32_t owner = None)
        {
            Open(label, hint, Screen::Results, owner, view);
        }

        void Filters(Page& p)
        {
            auto& l = p.list;
            const bool global = l.view == View::Search;
            const char* help = l.view == View::Links ? LOC("Search relations or names. Use #123 for an exact key.") :
                l.view == View::Files || (global && l.kind == 3) ? LOC("Enter part of an archive path (up to 47 bytes).") :
                l.view == View::Tables || (global && l.kind == 2) ? LOC("Search table names.") :
                global && !l.kind ? LOC("Search names, tables or path fragments (up to 47 bytes). Use #123 for an exact record key.") :
                LOC("Search names or tables. Use #123 for an exact record key.");
            bool changed = ui::Search(l.query, sizeof(l.query), help, true);
            const char* kinds[] = { LOC("All"), LOC("Records"), LOC("Tables"), LOC("Archive entries") };
            const char* ships[] = { LOC("All vehicles and characters"), LOC("Vehicles"), LOC("Characters"),
                LOC("Focused ships and boats"), LOC("Linked ship stations") };
            const char* quests[] = { LOC("All records"), LOC("Quest groups"), LOC("Quests"), LOC("Gauges"),
                LOC("Focused quest groups"), LOC("Focused quests"), LOC("Focused gauges") };
            const char* items[] = { LOC("All records"), LOC("Focused ocean items") };
            const char* regions[] = { LOC("All records"), LOC("Focused ocean regions") };
            switch (l.view)
            {
            case View::Ships:
                changed |= ui::Combo(LOC("Definitions"), &l.kind, ships, 5,
                    LOC("These are definitions, not save progress or player-owned actors."), true);
                break;
            case View::Quests:
                changed |= ui::Combo(LOC("Definitions"), &l.kind, quests, 7,
                    LOC("Catalog definitions and decoded links only; no save progress is read."), true);
                break;
            case View::Ocean:
                changed |= ui::Combo(LOC("Definitions"), &l.kind, regions, 2,
                    l.kind ? LOC("Browse focused ocean and island region definitions.") : LOC("Search names or tables. Use #123 for an exact record key."), true);
                break;
            case View::Items:
                changed |= ui::Combo(LOC("Definitions"), &l.kind, items, 2, LOC("Item definitions, native groups, icons and references."), true);
                summary.tabChoices[0] = LOC("All groups");
                if (summary.equipment) summary.tabChoices[1] = LOC("Equipment");
                summary.categoryChoices[0] = LOC("All categories");
                changed |= ui::Combo(LOC("Group"), &l.tab, summary.tabChoices.data(),
                    static_cast<int>(summary.tabChoices.size()), LOC("Native top groups. Equipment uses tab order 1, not an equip type reference."), true);
                changed |= ui::Combo(LOC("Category"), &l.category, summary.categoryChoices.data(),
                    static_cast<int>(summary.categoryChoices.size()), LOC("Filter by resolved native group. All includes items without a resolved category."), true);
                break;
            case View::Incoming:
                if (summary.links.at(p.owner).crew)
                {
                    const char* options[] = { LOC("All"), LOC("Ship stations") };
                    changed |= ui::Combo(LOC("Linked from"), &l.kind, options, 2, LOC("Only characters with decoded stations in this subset."), true);
                }
                break;
            case View::Search:
                changed |= ui::Combo(LOC("Kind"), &l.kind, kinds, 4, nullptr, true);
                break;
            default: break;
            }
            if (l.view != View::Links)
            {
                const char* states[] = { LOC("All"), StatusName(Status::Indexed), StatusName(Status::Header), StatusName(Status::Decoded),
                    StatusName(Status::Opaque), StatusName(Status::Unsupported), StatusName(Status::Encrypted) };
                changed |= ui::Combo(LOC("Readability"), &l.status, states, 7, nullptr, true);
            }
            if (changed || p.fresh)
            {
                l.Source(*data, summary, p.owner);
                p.fresh = false;
            }
        }

        void RecordRow(uint32_t id, const char* relation = nullptr)
        {
            const auto& r = data->records[id];
            const char* table = TableName(*data, r);
            const char* icon = Text(table) == "iteminfo" && !r.detail.icon.empty() ? r.detail.icon.c_str() : nullptr;
            char label[224], name[128], desc[384];
            const auto& source = r.detail.localName.empty() ? r.name : r.detail.localName;
            Short(name, source.empty() ? Text(LOC("Unnamed entry")) : Text(source));
            snprintf(label, sizeof(label), "#%llu  %s%s%s", static_cast<unsigned long long>(r.key),
                relation ? relation : "", relation ? ": " : "", name);
            const char* detail = Text(table) == "stringinfo" ? FieldValue(r, "Buffer") : r.name.c_str();
            snprintf(desc, sizeof(desc), "#%llu  |  %s  |  %s: %u  |  %s  |  %s", static_cast<unsigned long long>(r.key), table,
                LOC("Header ordinal"), r.row, StatusName(r.status), detail);
            Open(label, desc, Screen::Record, id, View::Search, icon, name);
        }

        void ReferenceRow(const Reference& ref)
        {
            Caption caption;
            const char* label = IndexedLabel(ref.label, caption);
            if (Resolved(*data, ref)) { RecordRow(ref.target, label); return; }
            char desc[240];
            snprintf(desc, sizeof(desc), "#%llu  |  %s  |  %s", static_cast<unsigned long long>(ref.key), ref.table.c_str(),
                    ref.baseName.empty() ? LOC("No unique DLC target was resolved. The table or key may be missing, unreadable or ambiguous.") :
                    LOC("Base-game name only. No linked DLC record."));
            ui::InfoRow(label, ref.baseName.empty() ? LOC("Unresolved") : LOC("Base game"), desc);
            if (!ref.baseName.empty()) Info(LOC("Base name"), ref.baseName);
        }

        void ResultRow(const Page& p, Hit h)
        {
            char label[220];
            if (h.kind == Kind::Record) RecordRow(h.id);
            else if (h.kind == Kind::Link) ReferenceRow(data->records[p.owner].detail.refs[h.id]);
            else if (h.kind == Kind::Table)
            {
                const auto& t = data->tables[h.id];
                const char* name = t.name.empty() ? LOC("Unknown table") : t.name.c_str();
                if (t.status == Status::Decoded || t.status == Status::Header)
                    snprintf(label, sizeof(label), "%s  |  %s  (%u)", name, StatusName(t.status), t.count);
                else snprintf(label, sizeof(label), "%s  |  %s", name, StatusName(t.status));
                Open(label, t.reason.empty() ? t.name.c_str() : LOC(t.reason.c_str()), Screen::Table, h.id, View::Search, nullptr, LOC("Table"));
            }
            else
            {
                const auto& f = data->files[h.id];
                const size_t slash = f.path.find_last_of("/\\");
                const char* leaf = f.path.c_str() + (slash == std::string::npos ? 0 : slash + 1);
                snprintf(label, sizeof(label), "%s  |  %s", *leaf ? leaf : LOC("Archive entry"), StatusName(f.status));
                Open(label, f.path.c_str(), Screen::File, h.id, View::Search, nullptr, LOC("Archive entry"));
            }
        }

        void List(Page& p, Budget& budget)
        {
            Filters(p);
            auto& l = p.list;
            l.Advance(*data, summary, p.owner, budget);
            if (l.complete && l.starts.size() > 1)
            {
                if (Pager(l.page, l.starts.size())) l.SetPage();
            }
            else if (!l.complete) Ratio(LOC("Searching"), l.cursor, l.total);
            l.FillPage(*data, summary, p.owner, budget);
            if (!l.complete) Number(LOC("Matches"), l.found);
            else if (l.filled < l.targetCount) Ratio(LOC("Preparing page"), l.filled, l.targetCount);
            else if (!l.found)
            {
                ui::InfoRow(LOC("No matches"), LOC("0"), l.total || l.kind ? LOC("Try a different filter or search.") :
                    LOC("No indexed definitions for this selection. Check table readability in Catalog & Sources."));
            }
            else Number(LOC("Matches"), l.found, l.view >= View::Diving && l.view <= View::Cannon ? LOC("Name matches only, not verified gameplay parameters.") : nullptr);
            // Skip offscreen formatting and icon requests. Each reference may
            // occupy an additional line for a base-only label.
            for (size_t i = 0; i < l.filled; ++i)
            {
                const auto& ms = ui::CurMS();
                if (l.view != View::Links && (ui::g_rowIndex < ms.scroll || ui::g_rowIndex >= ms.scroll + ui::kMaxVisible))
                    ++ui::g_rowIndex;
                else ResultRow(p, l.hits[i]);
            }
        }

        void FileLink(const char* label, uint32_t id)
        {
            if (id < data->files.size()) Open(label, data->files[id].path.c_str(), Screen::File, id);
            else ui::InfoRow(label, LOC("Not indexed"));
        }

        void FilePage(const File& f)
        {
            ui::ListJump();
            Info(LOC("Virtual path"), f.path);
            Readability(f.status, f.reason);
            char path[80];
            snprintf(path, sizeof(path), "dlc/dlc_01/%04u/0.pamt", f.chunk);
            Info(LOC("File index"), path);
            Number(LOC("PAMT entry offset"), f.indexOffset, LOC("Byte offset of the index entry, not the stored payload."));
            snprintf(path, sizeof(path), "dlc/dlc_01/%04u/%u.paz", f.chunk, f.paz);
            Info(LOC("Archive"), path);
            Number(LOC("PAZ byte offset"), f.offset, LOC("Start of the stored file, not a decoded record offset."));
            Number(LOC("Stored bytes"), f.stored);
            Number(LOC("Declared bytes"), f.size, LOC("Uncompressed size listed by the index. This does not imply decoding succeeded."));
            Number(LOC("Compression code"), f.comp);
            Origin();
        }

        void TablePage(const Table& t, uint32_t id)
        {
            ui::ListJump();
            Info(LOC("Table"), t.name);
            Readability(t.status, t.reason);
            if (t.status == Status::Decoded || t.status == Status::Header) Number(LOC("Header records"), t.count);
            else ui::InfoRow(LOC("Header records"), LOC("Unknown"));
            if (t.count && t.first <= data->records.size() && t.count <= data->records.size() - t.first)
                Browse(LOC("Browse records"), LOC("Search this table by name or numeric key."), View::Rows, id);
            FileLink(LOC("Header file"), t.header);
            FileLink(LOC("Body file"), t.body);
            Origin();
        }

        void Technical(Page& p)
        {
            const auto& r = data->records[p.owner];
            const auto& fields = r.detail.fields;
            if (fields.size() <= PageSize) ui::ListJump();
            auto& display = displayScratch;
            game::dlc::browse::Display(display, r, TableName(*data, r));
            Info(LOC("Display name"), display.empty() ? Text(LOC("Unnamed entry")) : Text(display));
            Caption category;
            if (!r.detail.category.empty()) Info(LOC("Category"), Category(TableName(*data, r), r.detail.category, category));
            Info(LOC("Table"), TableName(*data, r));
            if (!r.name.empty()) Info(LOC("Authored name"), r.name);
            Number(LOC("Numeric key"), r.key, LOC("Authored key in this table. Not a runtime ID or a header ordinal."));
            Number(LOC("Header ordinal"), r.row, LOC("Position in the archive header, not a resident row index."));
            Number(LOC("Header byte offset"), r.headerOffset, LOC("Byte offset within the decoded header."));
            Number(LOC("Body byte offset"), r.bodyOffset, LOC("Start of the serialized range in the decoded body, not a PAZ offset."));
            Number(LOC("Serialized bytes"), r.bodySize, LOC("Length of the serialized range, not an in-memory structure size."));
            if (r.table < data->tables.size())
            {
                const auto& t = data->tables[r.table];
                FileLink(LOC("Header file"), t.header);
                FileLink(LOC("Body file"), t.body);
            }
            Readability(r.status, r.reason);
            Pager(p.fieldPage, (fields.size() + PageSize - 1) / PageSize);
            const size_t first = (p.fieldPage - 1) * PageSize;
            for (size_t i = first; i < std::min(fields.size(), first + PageSize); ++i)
                ShowField(TableName(*data, r), fields[i]);
            if (!r.detail.icon.empty()) Info(LOC("Icon name"), r.detail.icon);
            Origin();
        }

        void Definition(Page& p)
        {
            const auto& r = data->records[p.owner];
            const auto& d = r.detail;
            ui::ListJump();
            const Text table = TableName(*data, r);
            auto& display = displayScratch;
            game::dlc::browse::Display(display, r, table);
            if (!display.empty()) Info(LOC("Display name"), display);
            else Info(LOC("Display name"), LOC("Unnamed entry"));
            Caption category;
            if (table == "iteminfo" && !d.icon.empty())
            {
                char name[128], categoryName[224];
                if (display.empty()) Short(name, LOC("Unnamed entry"));
                else Short(name, display);
                const char* categoryText = d.category.empty() ? "" : Category(table, d.category, category);
                Short(categoryName, categoryText);
                ui::SetTooltipPreview(name, d.icon.c_str(), categoryName);
            }
            Info(LOC("Table"), table);
            if (!r.name.empty()) Info(LOC("Authored name"), r.name);
            Number(LOC("Numeric key"), r.key);
            Readability(r.status, r.reason);
            if (!d.category.empty()) Info(LOC("Category"), Category(table, d.category, category));
            static constexpr Text preferred[][5] = {
                {"Tier", "Stack limit", "Equipable level", "Max endurance", "Item type"},
                {"Max seats", "Cargo seats", "Max attachments", "Seat configs", ""},
                {"Stations", "Members", "", "", ""},
                {"Region type", "Town", "Wild", "Non-play zone", "Child regions"},
                {"Quest type", "Quests", "Developer", "Completable", ""},
                {"Quest category", "Repeatable", "Continuous mission", "Playable missions", "Playable stages"},
                {"Gauge type", "Progress rules", "", "", ""}
            };
            const size_t detailType = table == "iteminfo" ? 0 : table == "vehicleinfo" ? 1 :
                table == "characterinfo" ? 2 : table == "regioninfo" ? 3 : table == "questgroupinfo" ? 4 :
                table == "questinfo" ? 5 : table == "questgaugeinfo" ? 6 : 7;
            size_t fieldCount = 0;
            if (detailType < 7 && r.status == Status::Decoded)
            {
                for (Text wanted : preferred[detailType])
                {
                    if (fieldCount == 3) break;
                    if (wanted.empty()) continue;
                    for (const auto& field : d.fields)
                        if (field.label == wanted) { ShowField(table, field); ++fieldCount; break; }
                }
            }
            const auto in = summary.links.find(p.owner);
            char label[120];
            if (!d.refs.empty())
            {
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("References"), d.refs.size());
                Browse(label, LOC("Follow decoded references or inspect unresolved keys."), View::Links, p.owner);
            }
            if (in != summary.links.end())
            {
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Linked from"), in->second.sources.size());
                Browse(label, in->second.crew ? LOC("Definitions referencing this record. Filter for characters with decoded ship stations.") :
                    LOC("Distinct records pointing here through resolved DLC references."), View::Incoming, p.owner);
            }
            Open(LOC("Record Details"), LOC("Open technical record metadata and source files."), Screen::Technical, p.owner);
            if (d.fields.size() > fieldCount) ui::InfoRow(LOC("Additional fields"), LOC("Open Record Details for the complete technical field list."));
        }

        void Issues(Page& p)
        {
            const auto& issues = data->issues;
            Pager(p.fieldPage, (issues.size() + PageSize - 1) / PageSize);
            const size_t first = (p.fieldPage - 1) * PageSize;
            for (size_t i = first; i < std::min(issues.size(), first + PageSize); ++i)
                ShowIssue(LOC("Issue"), issues[i]);
        }

        void Refresh()
        {
            if (ui::Option(LOC("Refresh catalog"), LOC("Read the archive indexes again and discard the previous results.")))
            {
                refresh = true;
                ResetSelection();
            }
        }

        void CatalogPage()
        {
            ui::ListJump();
            if (Summary::Total(*data)) Browse(LOC("Search all"), LOC("Find records, tables and archive entries across the dataset."), View::Search);
            if (!data->records.empty()) Browse(LOC("All records"), LOC("Search names or tables. Use #123 for an exact record key."), View::Records);
            if (!data->tables.empty()) Browse(LOC("All tables"), LOC("Inspect headers, body files and readability."), View::Tables);
            if (!data->files.empty()) Browse(LOC("All archive entries"), LOC("Search paths including opaque, unsupported and encrypted files."), View::Files);
            if (!data->issues.empty())
            {
                char label[96];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Catalog issues"), data->issues.size());
                Open(label, LOC("Coverage may be incomplete. Inspect the reported reasons."), Screen::Issues);
            }
            Refresh();
            Info(LOC("Game version"), core::GetGameVersionDisplay());
            ui::InfoRow(LOC("Files on disk"), data->manifestCount ? LOC("Manifests found") : LOC("No manifests found"),
                LOC("Files on disk do not establish ownership or activation."));
            Origin();
            Ratio(LOC("Parsed manifests"), data->manifests, data->manifestCount, LOC("Readable PAMT indexes out of those discovered."));
            Number(LOC("Archive entries"), data->files.size(), LOC("Index entries, not unique objects or owned content."));
            Number(LOC("Tables"), data->tables.size());
            Number(LOC("Header records"), data->records.size());
            Ratio(LOC("Decoded records"), summary.records[size_t(Status::Decoded)], data->records.size(), LOC("Records with verified fields, including partial decodes, out of all header records."));
            auto coverage = [](const char* title, const auto& counts, size_t total) {
                for (size_t i = 0; i < counts.size(); ++i) if (counts[i])
                {
                    char label[112];
                    snprintf(label, sizeof(label), "%s: %s", title, StatusName(static_cast<Status>(i)));
                    Ratio(label, counts[i], total);
                }
            };
            coverage(LOC("Files"), summary.files, data->files.size());
            coverage(LOC("Tables"), summary.tables, data->tables.size());
            coverage(LOC("Records"), summary.records, data->records.size());
        }

        void Home()
        {
            if (!Summary::Total(*data)) ui::InfoRow(LOC("Catalog"), LOC("No indexed data"));
            if (!data->records.empty())
            {
                Browse(LOC("All records"), LOC("Search names or tables. Use #123 for an exact record key."), View::Records);
                Browse(LOC("Items & Equipment"), LOC("Item definitions, native groups, icons and references."), View::Items);
                Browse(LOC("Ships, Vehicles & Crew"), LOC("Browse vehicles, character definitions and decoded ship stations."), View::Ships);
                Browse(LOC("Regions"), LOC("Search names or tables. Use #123 for an exact record key."), View::Ocean);
                Browse(LOC("Quests, Groups & Gauges"), LOC("Read quest definitions and follow their actual links."), View::Quests);
            }
            ui::Submenu(LOC("Catalog & Sources"), "dlc_catalog", LOC("Search all files and records, check coverage and refresh the catalog."));
            if (std::any_of(summary.topics.begin(), summary.topics.end(), [](size_t n) { return n != 0; }))
                ui::Submenu(LOC("Mechanics"), "dlc_mechanics", LOC("Grouped name searches only. These matches do not establish gameplay parameters."));
            if (!data->issues.empty()) Number(LOC("Catalog issues"), data->issues.size(), LOC("See Catalog & Sources for details."));
        }

        void Mechanics()
        {
            ui::ListJump();
            for (size_t i = 0; i < summary.topics.size(); ++i) if (summary.topics[i])
            {
                const auto topic = Mechanic(i);
                char label[120];
                snprintf(label, sizeof(label), "%s  (%zu)", topic.title, summary.topics[i]);
                Browse(label, LOC("Name matches only, not verified gameplay parameters."), topic.view);
            }
        }

        void Render(Text cur)
        {
            if (!started || refresh) Start();
            if (!failed)
            {
                loader.Step();
                if (generation != loader.Generation()) { Invalidate(); generation = loader.Generation(); }
                data = loader.Get();
            }
            Budget budget;
            if (data && !summary.Ready(*data))
            {
                summary.Advance(*data, budget);
            }
            if (data && summary.Ready(*data) && !summary.choicesPrepared) summary.PrepareChoices();
            while (!trail.empty() && cur != trail.back().id) trail.pop_back();
            ui::Begin(trail.empty() ? nullptr : trail.back().title);
            if (cur.empty())
            {
                ui::ListJump();
                ui::Submenu("Charting the Unknown", "dlc_guide",
                    LOC("Choose a topic to see how to start. This guide does not read your save."));
            }
            if (cur == "dlc_guide") ExpansionGuide();
            else if (!data)
            {
                if (!failed && loader.Busy())
                {
                    char progress[24];
                    snprintf(progress, sizeof(progress), "%u%%", loader.Progress());
                    ui::InfoRow(LOC("Indexing DLC"), progress);
                }
                else
                {
                    ui::InfoRow(LOC("Catalog"), LOC("Unavailable"), failed ? LOC("Could not locate the game directory.") : LOC("No catalog was published."));
                    Refresh();
                }
            }
            else if (!summary.Ready(*data)) Ratio(LOC("Organizing catalog"), summary.cursor, Summary::Total(*data));
            else if (cur.empty()) Home();
            else if (cur == "dlc_catalog") CatalogPage();
            else if (cur == "dlc_mechanics") Mechanics();
            else if (trail.empty()) ui::InfoRow(LOC("Selection expired"), LOC("Go back"), LOC("The catalog changed. Return to the list and select a new entry."));
            else
            {
                auto& p = trail.back();
                switch (p.screen)
                {
                case Screen::Results: List(p, budget); break;
                case Screen::Record: Definition(p); break;
                case Screen::Technical: Technical(p); break;
                case Screen::File: FilePage(data->files[p.owner]); break;
                case Screen::Table: TablePage(data->tables[p.owner], p.owner); break;
                case Screen::Issues: Issues(p); break;
                }
            }
            ui::End();
        }
    };
}

    void RenderDlc(const char* cur)
    {
        static Browser browser;
        browser.Render(cur ? cur : "");
    }
}
