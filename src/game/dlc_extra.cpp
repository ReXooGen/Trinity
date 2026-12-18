#include "dlc_extra.h"
#include "pak_index.h"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

namespace trinity::game::dlc
{
namespace
{
    constexpr uint32_t BlankString = 0xEAC5E173u;
    constexpr uint32_t MaxLinks = 1024;

    struct Reader
    {
        const uint8_t* p;
        size_t left;
        bool ok = true;

        const uint8_t* take(size_t n)
        {
            if (!ok || n > left) { ok = false; return nullptr; }
            const auto* start = p;
            p += n;
            left -= n;
            return start;
        }

        template<class T> T read()
        {
            T value{};
            if (auto src = take(sizeof(value))) std::memcpy(&value, src, sizeof(value));
            return value;
        }

        uint8_t flag()
        {
            const auto v = read<uint8_t>();
            if (v > 1) ok = false;
            return v;
        }

        uint32_t count(size_t stride, uint32_t limit = 512)
        {
            const auto n = read<uint32_t>();
            if (n > limit || n > left / stride) { ok = false; return 0; }
            return n;
        }

        std::string_view utf8(uint32_t limit = 4096)
        {
            const auto n = count(1, limit);
            const auto* s = reinterpret_cast<const char*>(take(n));
            if (!s || !n) return {};
            std::string_view view{s, n};
            if (view.find('\0') != view.npos || !pak::ValidNameUtf8(view)) { ok = false; return {}; }
            return view;
        }

        uint64_t localized()
        {
            const auto kind = read<uint8_t>();
            const auto token = read<uint64_t>();
            const auto text = utf8(24);
            if (!ok) return 0;
            if (!token)
            {
                if (kind != 0 || !text.empty()) ok = false;
                return 0;
            }
            if (text.empty()) { ok = false; return 0; }
            uint64_t parsed = 0;
            const auto res = std::from_chars(text.data(), text.data() + text.size(), parsed);
            if (res.ec != std::errc{} || res.ptr != text.data() + text.size() || parsed != token)
            {
                ok = false;
                return 0;
            }
            return token;
        }
    };

    void num(Detail& d, std::string label, uint64_t value)
    {
        d.fields.push_back({std::move(label), std::to_string(value)});
    }

    void yesno(Detail& d, const char* label, uint8_t value)
    {
        d.fields.push_back({label, value ? "Yes" : "No"});
    }

    void ref(Detail& d, std::string label, const char* table, uint32_t key)
    {
        if (key && (std::string_view(table) != "stringinfo" || key != BlankString))
            d.refs.push_back({std::move(label), table, key, None, {}});
    }

    // gameplayvariableinfo:
    //   u32 _key, u32 _staticInfoIndex, u8 _isBlocked, u8 _initialVariable, u32 len + UTF-8 _devMemo
    bool DecodeGameplayVariable(Reader& r, Record& record, Detail& d)
    {
        const auto key = r.read<uint32_t>();
        const auto staticIdx = r.read<uint32_t>();
        const auto blocked = r.flag();
        const auto initial = r.read<uint8_t>();
        const auto memo = r.utf8(1024);
        if (!r.ok || r.left || key != record.key) return false;

        if (record.name.find("BaseCamp") != std::string::npos) d.category = "Base camp";
        else if (record.name.find("House_Construction") != std::string::npos ||
                 record.name.find("Housing") != std::string::npos) d.category = "House construction";
        else if (record.name.find("Ocean") != std::string::npos ||
                 record.name.find("DLC") != std::string::npos) d.category = "DLC / Ocean";
        else d.category = "Gameplay variable";

        d.fields.reserve(5);
        num(d, "Static index", staticIdx);
        yesno(d, "Blocked", blocked);
        num(d, "Initial value", initial);
        if (!memo.empty()) d.fields.push_back({"Dev memo", std::string(memo)});
        return true;
    }

    // housingobjectgroupinfo:
    //   u16 _key, u32 _staticInfoIndex, u8 _isBlocked, u32 _icon (stringinfo),
    //   localized _name, u16 _parentGroup, u32 _unk, u32 count + count * u16 _members (housingobjectinfo)
    bool DecodeHousingObjectGroup(Reader& r, Record& record, Detail& d)
    {
        const auto key = r.read<uint16_t>();
        const auto staticIdx = r.read<uint32_t>();
        const auto blocked = r.flag();
        const auto icon = r.read<uint32_t>();
        const auto nameToken = r.localized();
        const auto parentGroup = r.read<uint16_t>();
        const auto orderOrFlags = r.read<uint32_t>();
        const auto count = r.count(2, MaxLinks);
        const auto* memberBytes = r.take(size_t(count) * 2);
        if (!r.ok || r.left || key != record.key) return false;

        d.category = "Housing furniture group";
        d.fields.reserve(5);
        num(d, "Static index", staticIdx);
        yesno(d, "Blocked", blocked);
        if (nameToken) num(d, "Name token", nameToken);
        if (orderOrFlags) num(d, "Flags", orderOrFlags);
        num(d, "Members", count);

        d.refs.reserve(count + 2);
        ref(d, "Group icon", "stringinfo", icon);
        ref(d, "Parent group", "housingobjectgroupinfo", parentGroup);
        Reader members{memberBytes, size_t(count) * 2};
        for (uint32_t i = 0; i < count; ++i)
            ref(d, "Member", "housingobjectinfo", members.read<uint16_t>());
        return true;
    }

    // housingobjectinfo (verified prefix across all 1,276 rows):
    //   +0 u16 _key, +2 u32 _staticInfoIndex, +6 u8 _isBlocked, +7 u8 _objectType,
    //   +8..18 (11 bytes), +19 u32 _stringInfo, +23 u32 _gimmickInfo, +27 u32 _unk,
    //   +31 u16 _housingObjectGroupInfo, +33 u16 _placementFlags
    bool DecodeHousingObject(const uint8_t* b, size_t size, Record& record, Detail& d)
    {
        if (size < 36) return false;
        Reader r{b, size};
        const auto key = r.read<uint16_t>();
        const auto staticIdx = r.read<uint32_t>();
        const auto blocked = r.flag();
        const auto objType = r.read<uint8_t>();
        r.take(11);
        const auto strKey = r.read<uint32_t>();
        const auto gimmickKey = r.read<uint32_t>();
        r.take(4);
        const auto groupKey = r.read<uint16_t>();
        const auto placeFlags = r.read<uint16_t>();
        if (!r.ok || key != record.key) return false;

        d.category = "Housing object";
        d.fields.reserve(5);
        num(d, "Static index", staticIdx);
        yesno(d, "Blocked", blocked);
        num(d, "Object type", objType);
        if (placeFlags) num(d, "Placement flags", placeFlags);

        d.refs.reserve(3);
        ref(d, "Icon", "stringinfo", strKey);
        ref(d, "Gimmick", "gimmickinfo", gimmickKey);
        ref(d, "Housing group", "housingobjectgroupinfo", groupKey);
        return true;
    }

    // houseinfo (24/24 verified exact match):
    //   u16 _key, u32 _staticInfoIndex, u8 _isBlocked, u8 _placementType,
    //   u8 _hasUnlockCond (0 -> none; 1 -> 12-byte observed condition arm),
    //   u32 _usablePlacementTypeFlag, u32 _pivotLevelGimmickSceneObjectInfo,
    //   float _floorHeight, u32 _overridePlacementLimit, localized _houseName,
    //   u32 regionCount * { u32 _regionKey, u32 _phaseHash, u32 len + UTF-8 _phaseName }
    bool DecodeHouse(Reader& r, Record& record, Detail& d)
    {
        const auto key = r.read<uint16_t>();
        const auto staticIdx = r.read<uint32_t>();
        const auto blocked = r.flag();
        const auto placement = r.read<uint8_t>();
        const auto hasCond = r.flag();
        if (hasCond) r.take(12);
        const auto usableFlags = r.read<uint32_t>();
        const auto pivotKey = r.read<uint32_t>();
        const auto floorHeight = r.read<float>();
        const auto placementLimit = r.read<uint32_t>();
        const auto nameToken = r.localized();
        const auto regionCount = r.count(12, 128);
        if (!r.ok || key != record.key || !std::isfinite(floorHeight)) return false;

        std::vector<std::string> phases;
        std::vector<uint32_t> phaseKeys;
        phases.reserve(regionCount);
        phaseKeys.reserve(regionCount);
        for (uint32_t i = 0; i < regionCount; ++i)
        {
            const auto phaseKey = r.read<uint32_t>();
            r.take(4); // hash
            const auto phaseName = r.utf8(256);
            if (!r.ok) return false;
            phaseKeys.push_back(phaseKey);
            phases.emplace_back(phaseName);
        }
        if (!r.ok || r.left) return false;

        if (record.name.find("CastleHouse") != std::string::npos) d.category = "Castle house";
        else if (record.name.find("ManagementHouse") != std::string::npos) d.category = "Management facility";
        else d.category = "Player house";

        d.fields.reserve(9 + phases.size());
        num(d, "Static index", staticIdx);
        yesno(d, "Blocked", blocked);
        num(d, "Placement type", placement);
        yesno(d, "Has unlock condition", hasCond);
        {
            char buf[32];
            snprintf(buf, sizeof(buf), "%.1f", floorHeight);
            d.fields.push_back({"Floor height", buf});
        }
        if (placementLimit) num(d, "Placement limit", placementLimit);
        num(d, "Usable placement flag", usableFlags);
        if (nameToken) num(d, "Name token", nameToken);
        num(d, "Region phases", regionCount);
        for (size_t i = 0; i < phases.size(); ++i)
        {
            if (!phases[i].empty())
                d.fields.push_back({"Phase " + std::to_string(i + 1), phases[i]});
        }

        d.refs.reserve(1 + phaseKeys.size());
        ref(d, "Pivot scene object", "levelgimmicksceneobjectinfo", pivotKey);
        for (uint32_t pk : phaseKeys)
            ref(d, "House region trigger", "gameplaytrigger", pk);
        return true;
    }

    // entitlementinfo (37/37 verified exact match):
    //   u16 _key, u32 _staticInfoIndex, u8 _isBlocked, u16 _flags,
    //   u32 _icon (stringinfo), u32 _subIcon (stringinfo),
    //   localized _name, localized _desc,
    //   u32 rewardCount + rewardCount * u32 _dropSetKey (dropsetinfo),
    //   u32 platformCount + platformCount * { utf8 platform, utf8 sku }
    bool DecodeEntitlement(Reader& r, Record& record, Detail& d)
    {
        const auto key = r.read<uint16_t>();
        const auto staticIdx = r.read<uint32_t>();
        const auto blocked = r.flag();
        r.take(2);
        const auto icon = r.read<uint32_t>();
        const auto subIcon = r.read<uint32_t>();
        const auto nameToken = r.localized();
        const auto descToken = r.localized();
        const auto rewardCount = r.count(4, 64);
        std::vector<uint32_t> rewards;
        rewards.reserve(rewardCount);
        for (uint32_t i = 0; i < rewardCount; ++i) rewards.push_back(r.read<uint32_t>());
        const auto platformCount = r.count(8, 32);
        std::vector<std::pair<std::string, std::string>> platforms;
        platforms.reserve(platformCount);
        for (uint32_t i = 0; i < platformCount; ++i)
        {
            const auto plat = r.utf8(64);
            const auto sku = r.utf8(128);
            if (!r.ok) return false;
            platforms.emplace_back(std::string(plat), std::string(sku));
        }
        if (!r.ok || r.left || key != record.key) return false;

        if (record.name.find("Drops_") != std::string::npos) d.category = "Twitch / event drops";
        else if (record.name.find("Purchase_") != std::string::npos) d.category = "Purchase bonus";
        else d.category = "DLC entitlement";

        d.fields.reserve(6 + platforms.size());
        num(d, "Static index", staticIdx);
        yesno(d, "Blocked", blocked);
        if (nameToken) num(d, "Name token", nameToken);
        if (descToken) num(d, "Description token", descToken);
        num(d, "Reward dropsets", rewardCount);
        for (const auto& [plat, sku] : platforms)
            d.fields.push_back({"Platform " + plat, sku});

        d.refs.reserve(2 + rewards.size());
        ref(d, "Icon", "stringinfo", icon);
        ref(d, "Secondary icon", "stringinfo", subIcon);
        for (uint32_t rk : rewards)
            ref(d, "Reward dropset", "dropsetinfo", rk);
        return true;
    }

    // dropsetinfo (strict exact-end decoder for unconditional entries):
    //   u32 _key, u32 _staticInfoIndex, u8 _isBlocked, 8B header,
    //   u32 groupCount * { u32 entryCount * entry }, 32B footer.
    //   Unconditional entry (b0 == 1, hasCond @ +11 == 0):
    //     +1 u32 targetKey, +9 u8 dtype (0=iteminfo, 4=knowledgeinfo, 13=gameplayvariableinfo),
    //     +33 u64 minCount, +41 u64 maxCount, +49 u16 0xFFFF, +51 u32 repeatKey (== targetKey),
    //     (+55 u8 gvVal for dtype==13).
    bool DecodeDropSet(Reader& r, Record& record, Detail& d)
    {
        const auto key = r.read<uint32_t>();
        const auto staticIdx = r.read<uint32_t>();
        const auto blocked = r.flag();
        r.take(8);
        const auto groupCount = r.count(4, 64);
        if (!r.ok || key != record.key) return false;

        uint32_t totalEntries = 0;
        for (uint32_t g = 0; g < groupCount; ++g)
        {
            const auto entryCount = r.count(55, 256);
            if (!r.ok) return false;
            for (uint32_t e = 0; e < entryCount; ++e)
            {
                const auto* hdr = r.take(12);
                if (!hdr || hdr[0] != 1 || hdr[11] != 0) return false;
                uint32_t targetKey = 0;
                std::memcpy(&targetKey, hdr + 1, 4);
                const uint8_t dtype = hdr[9];
                const size_t bodyLen = (dtype == 13) ? 44 : 43;
                const auto* rest = r.take(bodyLen);
                if (!rest) return false;
                uint16_t marker = 0;
                uint32_t repeatKey = 0;
                std::memcpy(&marker, rest + 37, 2);
                std::memcpy(&repeatKey, rest + 39, 4);
                if (marker != 0xFFFFu || repeatKey != targetKey) return false;

                ++totalEntries;
                if (dtype == 0)
                {
                    uint64_t minQty = 0, maxQty = 0;
                    std::memcpy(&minQty, rest + 21, 8);
                    std::memcpy(&maxQty, rest + 29, 8);
                    ref(d, "Drop item", "iteminfo", targetKey);
                    if (totalEntries <= 8 && maxQty > 1)
                        d.fields.push_back({"Drop #" + std::to_string(totalEntries) + " qty",
                            std::to_string(minQty) + " - " + std::to_string(maxQty)});
                }
                else if (dtype == 4)
                {
                    ref(d, "Drop knowledge", "knowledgeinfo", targetKey);
                }
                else if (dtype == 13)
                {
                    ref(d, "Set gameplay variable", "gameplayvariableinfo", targetKey);
                }
            }
        }
        const auto* footer = r.take(32);
        if (!footer || !r.ok || r.left) return false;
        uint32_t iconKey = 0;
        std::memcpy(&iconKey, footer + 24, 4);
        ref(d, "Icon", "stringinfo", iconKey);

        d.category = "Drop set";
        num(d, "Static index", staticIdx);
        yesno(d, "Blocked", blocked);
        num(d, "Drop groups", groupCount);
        num(d, "Drop entries", totalEntries);
        return true;
    }

    // platformachievementinfo (22/22 verified):
    //   u32 _key, u32 _staticInfoIndex, u8 _isBlocked, 7B, u32 _questKey (@16), 8B,
    //   5 platform ID utf8 strings, trailing metadata.
    bool DecodePlatformAchievement(Reader& r, Record& record, Detail& d)
    {
        const auto key = r.read<uint32_t>();
        const auto staticIdx = r.read<uint32_t>();
        const auto blocked = r.flag();
        r.take(7);
        const auto questKey = r.read<uint32_t>();
        r.take(8);
        std::string ids[5];
        for (int i = 0; i < 5; ++i)
        {
            const auto s = r.utf8(64);
            if (!r.ok) return false;
            ids[i] = std::string(s);
        }
        if (!r.ok || key != record.key) return false;

        d.category = "Achievement";
        d.fields.reserve(5);
        num(d, "Static index", staticIdx);
        yesno(d, "Blocked", blocked);
        if (!ids[0].empty()) d.fields.push_back({"Platform ID", ids[0]});
        ref(d, "Quest", "questinfo", questKey);
        return true;
    }
}

bool DecodeExtra(std::string_view table, const uint8_t* bytes, size_t size, Record& record)
{
    auto fail = [&](const char* msg) {
        record.detail = {};
        record.reason = msg;
        return false;
    };
    if (!bytes || (record.bodySize && size != record.bodySize)) return fail("Invalid row span");

    Detail d;
    Reader r{bytes, size};
    const char* note = "";
    bool ok = false;
    if (table == "gameplayvariableinfo") ok = DecodeGameplayVariable(r, record, d);
    else if (table == "housingobjectgroupinfo") ok = DecodeHousingObjectGroup(r, record, d);
    else if (table == "housingobjectinfo")
    {
        ok = DecodeHousingObject(bytes, size, record, d);
        note = "Partial: housing object prefix and links";
    }
    else if (table == "houseinfo") ok = DecodeHouse(r, record, d);
    else if (table == "entitlementinfo") ok = DecodeEntitlement(r, record, d);
    else if (table == "dropsetinfo") ok = DecodeDropSet(r, record, d);
    else if (table == "platformachievementinfo")
    {
        ok = DecodePlatformAchievement(r, record, d);
        note = "Partial: achievement quest link and platform ID";
    }
    else return false;

    if (!ok) return fail("Header only");
    record.detail = std::move(d);
    record.reason = note;
    return true;
}
}
