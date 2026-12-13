#include "dlc_quests.h"

#include <charconv>
#include <utility>

namespace trinity::game::dlc
{
namespace
{
    // Packed little-endian fields. Each fixed prefix is checked as a unit;
    // variable reads use Cursor and never cross the header's row boundary.
    uint32_t U16(const uint8_t* p)
    {
        return p[0] | (uint32_t(p[1]) << 8);
    }

    uint32_t U32(const uint8_t* p)
    {
        return U16(p) | (U16(p + 2) << 16);
    }

    uint64_t U64(const uint8_t* p)
    {
        return U32(p) | (uint64_t(U32(p + 4)) << 32);
    }

    bool Flags(const uint8_t* p, size_t count)
    {
        for (size_t i = 0; i < count; ++i)
            if (p[i] > 1) return false;
        return true;
    }

    struct List
    {
        const uint8_t* data = nullptr;
        uint32_t count = 0;
    };

    struct Cursor
    {
        const uint8_t* p;
        size_t left;

        const uint8_t* Take(size_t n)
        {
            if (n > left) return nullptr;
            const auto* start = p;
            p += n;
            left -= n;
            return start;
        }

        bool ReadList(size_t stride, List& out)
        {
            const auto* n = Take(4);
            if (!n || U32(n) > left / stride) return false;
            out.count = U32(n);
            out.data = Take(stride * out.count);
            return true;
        }

        bool SkipList(size_t stride)
        {
            List unused;
            return ReadList(stride, unused);
        }

        // These text references carry the ID twice: binary and decimal.
        // The decimal token isn't a translated name.
        bool Text(uint8_t kind, uint64_t& id)
        {
            const auto* header = Take(9);
            List token;
            if (!header || !ReadList(1, token) || token.count > 20) return false;
            id = U64(header + 1);
            if (!id) return !header[0] && !token.count;
            if (header[0] != kind || !token.count) return false;
            const auto* begin = reinterpret_cast<const char*>(token.data);
            const auto* end = begin + token.count;
            uint64_t value = 0;
            const auto result = std::from_chars(begin, end, value);
            return result.ec == std::errc{} && result.ptr == end && value == id;
        }
    };

    void Number(Detail& d, const char* label, uint64_t value)
    {
        d.fields.push_back({label, std::to_string(value)});
    }

    void Flag(Detail& d, const char* label, uint8_t value)
    {
        d.fields.push_back({label, value ? "Yes" : "No"});
    }

    void Ref(Detail& d, const char* label, const char* table, uint32_t key)
    {
        if (key) d.refs.push_back({label, table, key, None, {}});
    }

    void Refs(Detail& d, const List& list, const char* label, const char* table, size_t stride = 4)
    {
        for (size_t i = 0; i < list.count; ++i)
        {
            const auto* p = list.data + i * stride;
            Ref(d, label, table, stride == 2 ? U16(p) : U32(p));
        }
    }

    // Bound fan-out separately from the byte checks, including for corrupt
    // but internally consistent counts. No partial list is published.
    constexpr uint32_t MaxLinks = 1024;

    bool Region(const uint8_t* b, size_t size, Detail& d)
    {
        if (size < 33 || !Flags(b + 6, 5) || b[14] > 1) return false;
        Cursor in{b + 33, size - 33};
        uint64_t name;
        List knowledge, children, forbidden, domains, tags;
        if (!in.Text(17, name) || !in.ReadList(8, knowledge) || !in.ReadList(2, children) ||
            !in.ReadList(1, forbidden) || !in.ReadList(12, domains) || !in.ReadList(4, tags) ||
            in.left || children.count > MaxLinks || knowledge.count > MaxLinks) return false;

        d.category = "Region type " + std::to_string(b[11]);
        d.fields.reserve(10);
        d.refs.reserve(children.count + knowledge.count + 2);
        Ref(d, "Parent region", "regioninfo", U16(b + 17));
        Ref(d, "Knowledge", "knowledgeinfo", U32(b + 21));
        Ref(d, "Fog condition", "conditioninfo", U32(b + 25));
        Refs(d, children, "Child region", "regioninfo", 2);
        Refs(d, knowledge, "Entry knowledge", "knowledgeinfo", 8);
        Number(d, "Region type", b[11]);
        if (name) Number(d, "Map name ID", name);
        Flag(d, "Town", b[10]);
        Flag(d, "Wild", b[9]);
        Flag(d, "Non-play zone", b[8]);
        Flag(d, "Map disabled", b[7]);
        Flag(d, "Road pathfinding", b[14]);
        Number(d, "Child regions", children.count);
        Number(d, "Domain factions", domains.count);
        Number(d, "Tags", tags.count);
        return true;
    }

    bool Group(const uint8_t* b, size_t size, Detail& d)
    {
        if (size < 31 || !Flags(b + 6, 6)) return false;
        Cursor in{b + 31, size - 31};
        uint64_t name, desc;
        List quests;
        if (!in.Text(16, name) || !in.Text(16, desc) || !in.ReadList(4, quests) ||
            in.left || quests.count > MaxLinks) return false;

        d.category = "Quest type " + std::to_string(b[12]);
        d.fields.reserve(8);
        d.refs.reserve(quests.count);
        Number(d, "Quest type", b[12]);
        if (name) Number(d, "Name ID", name);
        if (desc) Number(d, "Description ID", desc);
        Flag(d, "Give up disabled", b[8]);
        Flag(d, "Developer", b[9]);
        Flag(d, "Completable", b[10]);
        Flag(d, "Auto save", b[11]);
        Number(d, "Quests", quests.count);
        Refs(d, quests, "Quest", "questinfo");
        return true;
    }

    bool Gauge(const uint8_t* b, size_t size, Detail& d)
    {
        // Parent key followed by two GameEventExecuteData (1 + 3*4 each).
        if (size < 39 || b[8] > 1) return false;
        Cursor in{b + 39, size - 39};
        List quests, targets, excluded, factions, nodes, progress;
        if (!in.ReadList(4, quests) || !in.ReadList(4, targets) || !in.ReadList(4, excluded) ||
            !in.ReadList(4, factions) || !in.ReadList(4, nodes)) return false;
        const auto* gauge = in.Take(13);
        if (!gauge || !in.ReadList(21, progress) || in.left) return false;
        const size_t links = size_t(quests.count) + targets.count + excluded.count + factions.count + nodes.count;
        if (links > MaxLinks) return false;

        d.category = "Gauge type " + std::to_string(gauge[12]);
        d.fields.reserve(6);
        d.refs.reserve(links + 1);
        Number(d, "Gauge type", gauge[12]);
        Number(d, "Percent (raw)", U64(gauge));
        Number(d, "Gauge time (raw)", U32(gauge + 8));
        Number(d, "Start event type", b[13]);
        Number(d, "End event type", b[26]);
        Number(d, "Progress rules", progress.count);
        Ref(d, "Parent quest", "questinfo", U32(b + 9));
        Refs(d, quests, "Gauge quest", "questinfo");
        Refs(d, targets, "Target mission", "missioninfo");
        Refs(d, excluded, "Excluded stage", "stageinfo");
        Refs(d, factions, "Faction", "factioninfo");
        Refs(d, nodes, "Faction node", "factionnodeinfo");
        return true;
    }

    struct QuestLists
    {
        List branches, executors, gauges, missions, stages, dialogMissions;
        bool hasCondition = false;
        uint32_t dialogs = 0;

        bool Read(Cursor& in)
        {
            if (!in.SkipList(1)) return false; // FactionStateData: active states
            const auto* present = in.Take(1);
            if (!present || *present > 1) return false;
            // The optional player condition is a polymorphic expression. Never
            // search its bytes for plausible keys or guess where lists resume.
            hasCondition = *present != 0;
            if (hasCondition) return in.left >= 46 && in.p[0] == 1;
            if (!in.Take(5) || !in.SkipList(4) || !in.ReadList(19, branches) ||
                !in.ReadList(4, executors) || !in.ReadList(4, gauges) || !in.ReadList(4, missions) ||
                !in.ReadList(4, stages) || !in.SkipList(1)) return false; // memo
            if (branches.count > MaxLinks || executors.count > MaxLinks || gauges.count > MaxLinks)
                return false;
            for (size_t i = 0; i < branches.count; ++i)
                if (!Flags(branches.data + i * 19 + 16, 3)) return false;
            const auto* count = in.Take(4);
            if (!count) return false;
            dialogs = U32(count);
            // Nested dialog filters have at least 19 fixed prefix bytes each.
            if (dialogs) return in.left >= 8 && dialogs <= (in.left - 8) / 19;
            return in.ReadList(4, dialogMissions) && in.left == 4; // final debug color
        }
    };

    bool Quest(const uint8_t* b, size_t size, Detail& d)
    {
        if (size < 47 || !Flags(b + 8, 5)) return false;
        Cursor in{b + 47, size - 47};
        if (!in.SkipList(1)) return false; // game start sub-timeline token
        const auto* play = in.Take(16);
        const auto* branch = in.Take(19);
        uint64_t name, desc;
        QuestLists lists;
        if (!play || !branch || !Flags(branch + 16, 3) || !in.Text(16, name) ||
            !in.Text(16, desc) || !lists.Read(in)) return false;

        d.category = "Quest category " + std::to_string(b[14]);
        d.fields.reserve(lists.hasCondition ? 10 : 15);
        d.refs.reserve(lists.branches.count + lists.executors.count + lists.gauges.count + 4);
        Number(d, "Quest type", b[13]);
        Number(d, "Quest category", b[14]);
        if (name) Number(d, "Name ID", name);
        if (desc) Number(d, "Description ID", desc);
        Flag(d, "New Game Plus", b[10]);
        Flag(d, "Repeatable", b[11]);
        Flag(d, "Continuous mission", b[12]);
        Number(d, "Playable missions", U32(play));
        Number(d, "Playable stages", U32(play + 12));
        Ref(d, "Quest group", "questgroupinfo", U16(b + 23));
        Ref(d, "NPC dialog condition", "conditioninfo", U32(b + 25));
        Ref(d, "Faction", "factioninfo", U32(b + 29));
        Ref(d, "Start mission", "missioninfo", U32(b + 43));
        Ref(d, "Start stage", "stageinfo", U32(play + 4));
        Ref(d, "Game start stage", "stageinfo", U32(play + 8));
        Ref(d, "Branch quest", "questinfo", U32(branch));
        Ref(d, "Branch condition", "conditioninfo", U32(branch + 4));
        if (lists.hasCondition)
        {
            d.fields.push_back({"Decode limit", "Faction player condition and following lists not decoded"});
            return true;
        }
        Number(d, "Missions", lists.missions.count);
        Number(d, "Stages", lists.stages.count);
        Number(d, "Branches", lists.branches.count);
        Number(d, "Gauges", lists.gauges.count);
        Number(d, "Dialog filters", lists.dialogs);
        if (lists.dialogs) d.fields.push_back({"Decode limit", "Dialog filters and following data not decoded"});
        Refs(d, lists.branches, "Branch quest", "questinfo", 19);
        Refs(d, lists.executors, "Executor quest", "questinfo");
        Refs(d, lists.gauges, "Gauge", "questgaugeinfo");
        return true;
    }
}

bool DecodeQuest(std::string_view table, const uint8_t* bytes, size_t size, Record& record)
{
    auto fail = [&](const char* reason) {
        record.detail = {};
        record.status = Status::Header;
        record.reason = reason;
        return false;
    };
    const bool narrow = table == "regioninfo" || table == "questgroupinfo";
    if (!narrow && table != "questinfo" && table != "questgaugeinfo")
        return fail("Unsupported quest table");
    if (!bytes || size != record.bodySize || size < (narrow ? 2u : 4u))
        return fail("Invalid definition row span");
    if (!record.key || record.key != (narrow ? U16(bytes) : U32(bytes)))
        return fail("Definition key differs from header");

    Detail detail;
    if (table == "regioninfo")
    {
        if (!Region(bytes, size, detail)) return fail("Invalid region fields or lists");
    }
    else if (table == "questgroupinfo")
    {
        if (!Group(bytes, size, detail)) return fail("Invalid quest group fields or list");
    }
    else if (table == "questgaugeinfo")
    {
        if (!Gauge(bytes, size, detail)) return fail("Invalid gauge events or lists");
    }
    else if (!Quest(bytes, size, detail)) return fail("Invalid quest fields or lists");
    record.detail = std::move(detail);
    record.reason.clear();
    record.status = Status::Decoded;
    return true;
}
} // namespace trinity::game::dlc
