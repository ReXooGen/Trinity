#include "dlc_menu.h"
#include "framework.h"
#include "widgets.h"
#include "ui_internal.h"
#include "../core/localization.h"
#include "../core/logger.h"
#include "../core/settings.h"
#include "../core/state.h"
#include "../core/version_detect.h"
#include "../game/dlc_catalog.h"
#include "../game/dlc_actions.h"
#include "../game/dlc_browse.h"
#include "../game/equipment.h"
#include "../game/inventory.h"
#include "../game/player.h"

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

    const char* OriginName(dlc::Origin o)
    {
        switch (o)
        {
        case dlc::Origin::NewInDlc: return LOC("New in DLC");
        case dlc::Origin::SharedWithBase: return LOC("Shared with base");
        default: return LOC("Unknown");
        }
    }

    Text CanonicalTable(Text t)
    {
        if (t == "factioninfo") return "faction";
        if (t == "factionnodeinfo") return "factionnode";
        return t;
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

    Text TableName(const Catalog& c, const Record& r)
    {
        return r.table < c.tables.size() && !c.tables[r.table].name.empty()
            ? Text(c.tables[r.table].name) : Text(LOC("Unknown table"));
    }

    bool ContainsICase(Text hay, Text needle)
    {
        if (needle.empty()) return true;
        if (hay.size() < needle.size()) return false;
        auto fold = [](char c) -> char { return (c >= 'A' && c <= 'Z') ? char(c + 32) : c; };
        for (size_t i = 0; i + needle.size() <= hay.size(); ++i)
        {
            size_t j = 0;
            while (j < needle.size() && fold(hay[i + j]) == fold(needle[j])) ++j;
            if (j == needle.size()) return true;
        }
        return false;
    }

    bool AnySub(Text hay, std::initializer_list<Text> needles)
    {
        for (Text n : needles) if (ContainsICase(hay, n)) return true;
        return false;
    }

    // Visually verified monochrome white category icons from 0012 (ui/texture/icon).
    // Non-item rows (menus, categories, kits, definitions) always use crisp icons;
    // actual iteminfo spawn/select rows always use the item's own artwork image.
    const char* VehicleCategoryIcon(Text name)
    {
        if (name == "Ship" || name == "Boat" || name == "Canoe")
            return "ItemIcon_ItemGroup_equip_ship";
        if (name == "PlayerWagon" || name == "1Horse2Wheels" || name == "1Horse4Wheels" || name == "2Horse4Wheels")
            return "ItemIcon_ItemGroup_equip_wagon";
        if (name == "ScooterWarmachine" || name == "WarMachine" ||
            name == "Airballoon_I" || name == "Airballoon_II" || name == "Airballoon_III")
            return "ItemIcon_ItemGroup_vehicle_special";
        if (name == "Cannon" || name == "Ballista" || name == "Crossbow" || name == "Singijeon")
            return "ItemIcon_ItemGroup_equip_weapon_range";
        return "ItemIcon_ItemGroup_equip_horse_armor";
    }

    const char* GroupCategoryIcon(Text name)
    {
        if (AnySub(name, {"ship", "boat", "sail"}))                          return "ItemIcon_ItemGroup_equip_ship";
        if (AnySub(name, {"wagon", "cart"}))                                 return "ItemIcon_ItemGroup_equip_wagon";
        if (AnySub(name, {"vehicle", "robot", "mech"}))                      return "ItemIcon_ItemGroup_vehicle_special";
        if (AnySub(name, {"house", "housing", "furniture", "camp", "bed", "collection"}))
            return "ItemIcon_ItemGroup_collection";
        if (AnySub(name, {"shield"}))                                        return "ItemIcon_ItemGroup_equip_weapon_shield";
        if (AnySub(name, {"dagger"}))                                        return "ItemIcon_ItemGroup_equip_weapon_onehanddagger";
        if (AnySub(name, {"range", "bow", "cannon", "gun"}))                 return "ItemIcon_ItemGroup_equip_weapon_range";
        if (AnySub(name, {"twohand"}))                                       return "ItemIcon_ItemGroup_twohand_weapon";
        if (AnySub(name, {"weapon", "sword", "spear", "mace", "axe"}))       return "ItemIcon_ItemGroup_weapon";
        if (AnySub(name, {"helm"}))                                          return "ItemIcon_ItemGroup_equip_armor_player_helm";
        if (AnySub(name, {"boot"}))                                          return "ItemIcon_ItemGroup_equip_armor_player_boots";
        if (AnySub(name, {"glove"}))                                         return "ItemIcon_ItemGroup_equip_armor_player_gloves";
        if (AnySub(name, {"cloak"}))                                         return "ItemIcon_ItemGroup_equip_armor_player_cloak";
        if (AnySub(name, {"backpack"}))                                      return "ItemIcon_ItemGroup_equip_backpack";
        if (AnySub(name, {"pet"}))                                           return "ItemIcon_ItemGroup_equip_pet_armor";
        if (AnySub(name, {"horse", "riding", "mount"}))                      return "ItemIcon_ItemGroup_equip_horse_armor";
        if (AnySub(name, {"armor"}))                                         return "ItemIcon_ItemGroup_armor";
        if (AnySub(name, {"ring"}))                                          return "ItemIcon_ItemGroup_equip_accessory_ring";
        if (AnySub(name, {"necklace"}))                                      return "ItemIcon_ItemGroup_equip_accessory_necklace";
        if (AnySub(name, {"earring"}))                                       return "ItemIcon_ItemGroup_equip_accessory_earring";
        if (AnySub(name, {"glasses"}))                                       return "ItemIcon_ItemGroup_equip_accessory_glasses";
        if (AnySub(name, {"accessory"}))                                     return "ItemIcon_ItemGroup_accessory";
        if (AnySub(name, {"abyss"}))                                         return "ItemIcon_ItemGroup_abyssgear";
        if (AnySub(name, {"artifact"}))                                      return "ItemIcon_ItemGroup_artifact";
        if (AnySub(name, {"treasuremap", "map"}))                            return "ItemIcon_ItemGroup_etc_treasuremap";
        if (AnySub(name, {"boss"}))                                          return "ItemIcon_ItemGroup_etc_quest_equip_special_boss";
        if (AnySub(name, {"quest"}))                                         return "ItemIcon_ItemGroup_etc_quest_memory";
        if (AnySub(name, {"recipe"}))                                        return "ItemIcon_ItemGroup_etc_book_recipe";
        if (AnySub(name, {"book"}))                                          return "ItemIcon_ItemGroup_etc_book";
        if (AnySub(name, {"wanted"}))                                        return "ItemIcon_ItemGroup_etc_document_wanted";
        if (AnySub(name, {"document", "letter", "paper"}))                   return "ItemIcon_ItemGroup_document_normal";
        if (AnySub(name, {"key", "permit", "license"}))                      return "ItemIcon_ItemGroup_etc_key";
        if (AnySub(name, {"potion", "elixir", "medical"}))                   return "ItemIcon_ItemGroup_potion";
        if (AnySub(name, {"food", "dish", "cook"}))                          return "ItemIcon_ItemGroup_dish";
        if (AnySub(name, {"ammo", "bullet", "bomb"}))                        return "ItemIcon_ItemGroup_ammo";
        if (AnySub(name, {"tool"}))                                          return "ItemIcon_ItemGroup_equip_tool";
        if (AnySub(name, {"money", "coin", "gold"}))                         return "ItemIcon_ItemGroup_money";
        if (AnySub(name, {"trade"}))                                         return "ItemIcon_ItemGroup_trade";
        if (AnySub(name, {"bag"}))                                           return "ItemIcon_ItemGroup_bag";
        return "ItemIcon_ItemGroup_goods";
    }

    const char* RecordIcon(const Catalog& c, const Record& r)
    {
        const Text table = TableName(c, r);
        // Actual items MUST display their real item artwork image.
        if (table == "iteminfo")
        {
            const char* own = browse::IconName(c, r);
            if (own && own[0]) return own;
            return GroupCategoryIcon(r.detail.categoryLabel.empty() ? Text(r.name) : Text(r.detail.categoryLabel));
        }
        // Non-item entries ALWAYS display clean monochrome category icons.
        if (table == "itemgroupinfo")          return GroupCategoryIcon(r.name);
        if (table == "vehicleinfo")            return VehicleCategoryIcon(r.name);
        if (table == "entitlementinfo")        return "ItemIcon_ItemGroup_etc_quest_equip_special_boss";
        if (table == "dropsetinfo")            return "ItemIcon_ItemGroup_artifact";
        if (table == "houseinfo")              return "ItemIcon_ItemGroup_collection";
        if (table == "housingobjectgroupinfo") return "ItemIcon_ItemGroup_equip_tool";
        if (table == "housingobjectinfo")      return "ItemIcon_ItemGroup_collection";
        if (table == "gameplayvariableinfo")   return "ItemIcon_ItemGroup_etc_key";
        if (table == "characterinfo")
            return r.detail.category == "Ship stations" ? "ItemIcon_ItemGroup_equip_ship" : "ItemIcon_ItemGroup_makeup_head";
        if (table == "regioninfo")             return "ItemIcon_ItemGroup_etc_treasuremap";
        if (table == "factionnode")            return "cd_icon_map_node_tooltip_protection_00";
        if (table == "gimmickinfo")
            return browse::detail::Maritime(r.name) ? "ItemIcon_ItemGroup_etc_lure" : "ItemIcon_ItemGroup_etc_treasuremap";
        if (table == "platformachievementinfo") return "ItemIcon_ItemGroup_equip_contributionitem";
        if (table == "questinfo" || table == "questgroupinfo") return "ItemIcon_ItemGroup_etc_quest_memory";
        if (table == "questgaugeinfo")         return "ItemIcon_ItemGroup_artifact";
        return "ItemIcon_ItemGroup_document_normal";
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
        if (r.key != ref.key || r.table >= c.tables.size()) return false;
        const Text actual = c.tables[r.table].name;
        return actual == ref.table || actual == CanonicalTable(ref.table);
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

    // A resolved item -> itemgroupinfo back-edge is the only membership proof.
    bool MemberOf(const Record& r, uint32_t group)
    {
        return std::any_of(r.detail.refs.begin(), r.detail.refs.end(), [group](const Reference& ref) {
            return ref.label == "Group member of" && ref.table == "itemgroupinfo" && ref.target == group;
        });
    }

    bool HouseText(Text s)
    {
        return browse::detail::Any(s, {"house", "housing", "camp", "furniture", "home", "stable", "inn", "manor", "cottage", "tent"});
    }

    // Item categories that read as housing/camp content. This is a presentation
    // grouping only; no unlock path is implied.
    bool HouseMatch(const Record& r)
    {
        if (!r.detail.categoryLabel.empty()) return HouseText(r.detail.categoryLabel);
        return HouseText(r.detail.category);
    }

    bool HouseFlagMatch(const Record& r)
    {
        return HouseText(r.name) || browse::detail::Any(r.name, {"basecamp", "graymanepond", "pailune"});
    }

    bool SeaGimmickMatch(const Record& r)
    {
        return browse::detail::Maritime(r.name) ||
               browse::detail::Any(r.name, {"shipyard", "harbor", "harbour", "coral", "turtleship", "bigship", "pirateship", "airbubble", "kelp"});
    }

    // Curated mod-menu presets shared by both 1-click bulk kits and instant
    // ItemAddRow spawner lists so counts and actions stay 100% consistent.
    enum class ItemPreset : uint8_t
    {
        None = 0,
        ShipTokens,
        ShipBlueprints,
        ShipKitAll,
        ShipUpgrades,
        DivingKit,
        RideCapsules,
        DlcWeapons,
        DlcArmorAndPacks,
        DlcGearKit,
        HousingBooks,
        HousingKit,
        HousingItems,
        AbyssAndTreasures,
        PermanentTokens,
        BossAndCampRewards,
        DlcConsumables,
    };

    bool IsShipBlueprint(const Record& r)
    {
        if (AnySub(r.name, {"item_ship_teleporter_"})) return true;
        return ContainsICase(r.name, "recipe_riding_") &&
               AnySub(r.name, {"ship", "boat", "canoe", "panokseon", "turtleship"});
    }

    bool IsShipUpgrade(const Record& r)
    {
        if (ContainsICase(r.detail.categoryLabel, "equip vehicle ship")) return true;
        if (AnySub(r.name, {"recipe_item_ship_", "recipe_item_bigship_", "recipe_item_smallship_",
                            "recipe_item_turtleship_", "recipe_item_hugeship_", "recipe_item_item_in_dpw_ship",
                            "recipe_item_item_in_dpfo_ship"}))
            return true;
        return r.origin == dlc::Origin::NewInDlc &&
               AnySub(r.name, {"item_ship_", "item_bigship_", "item_turtleship_", "item_smallship_",
                               "shiphandle", "shipanchor", "shipdeco"});
    }

    bool IsDivingKitItem(const Record& r)
    {
        return AnySub(r.name, {"diving_", "petarmor_diving_", "capsule_riding_underwater_",
                               "boss_reward_statsbreath", "recipe_potion_breath_", "recipe_diving_",
                               "recipe_petarmor_diving_"});
    }

    bool IsRideCapsuleOrAmulet(const Record& r)
    {
        if (AnySub(r.name, {"capsule_riding_", "warrobot_body_04", "warrobot_backpack_04",
                            "warrobot_foot_04", "recipe_book_warrobot_", "boss_reward_summonmerchant"}))
            return true;
        return ContainsICase(r.name, "riding_") && ContainsICase(r.name, "_amulet");
    }

    bool IsDlcWeapon(const Record& r)
    {
        if (r.origin != dlc::Origin::NewInDlc) return false;
        return AnySub(r.detail.categoryLabel, {"equip weapon", "weapon one hand", "weapon two hand",
                                               "weapon range", "weapon shield"});
    }

    bool IsDlcArmorOrPack(const Record& r)
    {
        if (r.origin != dlc::Origin::NewInDlc) return false;
        return AnySub(r.detail.categoryLabel, {"equip armor", "equip back pack", "equip accessory",
                                               "equip pet armor", "equip riding", "vehicle special"});
    }

    bool IsHousingBook(const Record& r)
    {
        return AnySub(r.name, {"recipe_book_housingobject_", "recipe_paper_housingobject_"});
    }

    bool IsHousingKitItem(const Record& r)
    {
        if (IsHousingBook(r)) return true;
        if (ContainsICase(r.name, "management_reward_")) return true;
        if (ContainsICase(r.name, "permit_") && AnySub(r.name, {"furniture", "housing", "house", "camp"})) return true;
        return false;
    }

    bool IsHousingSpawnItem(const Record& r)
    {
        if (IsHousingBook(r)) return true;
        return r.origin == dlc::Origin::NewInDlc &&
               (HouseMatch(r) || AnySub(r.name, {"_housing", "furniture", "housingobject"}));
    }

    bool IsAbyssOrTreasureItem(const Record& r)
    {
        if (ContainsICase(r.name, "boss_reward_statsbreath")) return true;
        if (r.origin != dlc::Origin::NewInDlc) return false;
        return AnySub(r.detail.categoryLabel, {"abyss gear", "sealed artifact", "treasure map"});
    }

    bool IsBossOrCampReward(const Record& r)
    {
        if (AnySub(r.name, {"boss_reward_statsbreath", "management_reward_"})) return true;
        return r.origin == dlc::Origin::NewInDlc && ContainsICase(r.name, "boss_reward_");
    }

    bool IsDlcConsumable(const Record& r)
    {
        if (r.origin != dlc::Origin::NewInDlc) return false;
        return AnySub(r.detail.categoryLabel, {"food", "medical", "craft recipe"}) ||
               AnySub(r.name, {"breath", "elixir", "potion"});
    }

    bool MatchesPreset(const Record& r, ItemPreset preset)
    {
        switch (preset)
        {
        case ItemPreset::None:               return true;
        case ItemPreset::ShipTokens:         return IsShipUnlockToken(r);
        case ItemPreset::ShipBlueprints:     return IsShipBlueprint(r);
        case ItemPreset::ShipKitAll:         return IsShipUnlockToken(r) || IsShipBlueprint(r);
        case ItemPreset::ShipUpgrades:       return IsShipUpgrade(r);
        case ItemPreset::DivingKit:          return IsDivingKitItem(r);
        case ItemPreset::RideCapsules:       return IsRideCapsuleOrAmulet(r);
        case ItemPreset::DlcWeapons:         return IsDlcWeapon(r);
        case ItemPreset::DlcArmorAndPacks:   return IsDlcArmorOrPack(r);
        case ItemPreset::DlcGearKit:         return IsDlcWeapon(r) || IsDlcArmorOrPack(r) || IsRideCapsuleOrAmulet(r);
        case ItemPreset::HousingBooks:       return IsHousingBook(r);
        case ItemPreset::HousingKit:         return IsHousingKitItem(r);
        case ItemPreset::HousingItems:       return IsHousingSpawnItem(r);
        case ItemPreset::AbyssAndTreasures:  return IsAbyssOrTreasureItem(r);
        case ItemPreset::PermanentTokens:    return IsPermanentUnlockToken(r);
        case ItemPreset::BossAndCampRewards: return IsBossOrCampReward(r);
        case ItemPreset::DlcConsumables:     return IsDlcConsumable(r);
        }
        return false;
    }

    // Collect every resolved iteminfo record ID rewarded by an entitlementinfo
    // or dropsetinfo record (deduped).
    void CollectPackItems(const Catalog& c, uint32_t recId, std::vector<uint32_t>& out)
    {
        if (recId >= c.records.size()) return;
        const auto& r = c.records[recId];
        auto addItem = [&](uint32_t id) {
            if (id < c.records.size() && TableName(c, c.records[id]) == "iteminfo" &&
                std::find(out.begin(), out.end(), id) == out.end())
                out.push_back(id);
        };
        for (const auto& ref : r.detail.refs)
        {
            if (ref.table == "iteminfo" && Resolved(c, ref)) addItem(ref.target);
            else if (ref.table == "dropsetinfo" && Resolved(c, ref))
            {
                for (const auto& dref : c.records[ref.target].detail.refs)
                    if (dref.table == "iteminfo" && Resolved(c, dref)) addItem(dref.target);
            }
        }
    }

    // Find actionable spawnable items (unlock tokens, blueprints, capsules,
    // riding amulets, WarRobot parts) matching a vehicleinfo record.
    void CollectVehicleItems(const Catalog& c, uint32_t itemTable, const Record& veh, std::vector<uint32_t>& out)
    {
        if (itemTable >= c.tables.size()) return;
        const auto& t = c.tables[itemTable];
        if (t.first > c.records.size() || t.count > c.records.size() - t.first) return;
        const Text v = veh.name;
        for (uint32_t i = 0; i < t.count; ++i)
        {
            const uint32_t id = t.first + i;
            const auto& r = c.records[id];
            if (r.name.empty()) continue;
            bool match = false;
            if (v == "Ship")
                match = IsShipUnlockToken(r) || IsShipBlueprint(r);
            else if (v == "ScooterWarmachine")
                match = ContainsICase(r.name, "capsule_riding_underwater_");
            else if (v == "WarMachine")
                match = AnySub(r.name, {"warrobot_body_04", "warrobot_backpack_04", "warrobot_foot_04", "recipe_book_warrobot_"});
            else if (v == "Bear")
                match = AnySub(r.name, {"riding_bear_amulet", "bear_dverkan_armor"});
            else if (v == "Wolf")
                match = AnySub(r.name, {"riding_wolf_amulet", "brindor_wolf_armor"});
            else if (v == "ReinDeer")
                match = AnySub(r.name, {"riding_deer_amulet", "florin_deer_armor"});
            else if (v == "AlpineIbex")
                match = AnySub(r.name, {"riding_alpineibex_amulet", "alpineibex_ent_armor"});
            else if (v == "Boar")
                match = AnySub(r.name, {"riding_warthog_amulet", "beldrak_warthog_armor"});
            else if (v == "Cannon")
                match = AnySub(r.name, {"item_ship_cannon_", "recipe_item_ship_cannon_"});
            if (match) out.push_back(id);
            if (out.size() >= 24) break;
        }
    }

    enum class View { Search, Records, Tables, Files, Items, Ships, Ocean, Quests, Diving, Durability, Sailing, Cannon, Rows, Links, Incoming, Definition };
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
    enum class Screen { Results, Record, Technical, File, Table, Issues, Guide, Mechanics };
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
        // A-Z record ids per definition table, built once per generation.
        std::array<std::vector<uint32_t>, FocusCount> sortedRows;
        std::array<bool, FocusCount> sortedReady{};
        size_t equipment = 0;
        std::string scratch;

        void EnsureSorted(const Catalog& c, size_t focus)
        {
            if (focus >= FocusCount || sortedReady[focus]) return;
            sortedReady[focus] = true;
            auto& ids = sortedRows[focus];
            for (const auto& span : definitions)
            {
                if (span.index != focus) continue;
                for (uint32_t i = 0; i < span.count; ++i) ids.push_back(span.first + i);
            }
            browse::SortByLabel(c.records, ids);
        }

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
                    // Mechanics counts only decoded definition rows; parser
                    // expressions and internal names never inflate them.
                    if (r.status == Status::Decoded && focus < FocusCount &&
                        !browse::detail::Internal(r.name))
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
        // Definition lists: one native table, optionally one native item group,
        // with section-level pre-filters applied before A-Z ordering.
        uint32_t tableFilter = None, groupFilter = None;
        bool crewOnly = false, housesOnly = false, decodedOnly = false, tokenOnly = false;
        bool newOnly = false, houseFlagsOnly = false, seaGimmicksOnly = false;
        ItemPreset preset = ItemPreset::None;
        bool spawnMode = false;
        std::vector<uint32_t> membership;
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
            if (tableFilter != None && r.table != tableFilter) return false;
            if (decodedOnly && r.status != Status::Decoded) return false;
            if (crewOnly && !IsCrew(c, r)) return false;
            if (housesOnly && !HouseMatch(r)) return false;
            if (newOnly && r.origin != dlc::Origin::NewInDlc) return false;
            if (houseFlagsOnly && !HouseFlagMatch(r)) return false;
            if (seaGimmicksOnly && !SeaGimmickMatch(r)) return false;
            if (preset != ItemPreset::None && !MatchesPreset(r, preset)) return false;
            if (groupFilter != None && !MemberOf(r, groupFilter)) return false;
            if (view >= View::Diving && view <= View::Cannon)
            {
                // Mechanics are decoded definition rows only; authored parser
                // expressions and internal names are not gameplay evidence.
                if (r.status != Status::Decoded || browse::DefinitionIndex(table) == browse::DefinitionCount ||
                    browse::detail::Internal(r.name)) return false;
            }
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

        void Source(const Catalog& c, Summary& s, uint32_t owner)
        {
            Reset();
            ranges.clear();
            membership.clear();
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
                for (const auto& t : s.definitions)
                    for (uint32_t i = 0; i < t.count; ++i) membership.push_back(t.first + i);
                browse::SortByLabel(c.records, membership);
                if (!membership.empty()) ranges.push_back({Kind::Record, 0, total += membership.size(), &membership});
                break;
            case View::Definition:
            {
                if (tableFilter == None || tableFilter >= c.tables.size()) break;
                const auto& t = c.tables[tableFilter];
                const size_t focus = browse::DefinitionIndex(t.name);
                if (focus < FocusCount)
                {
                    s.EnsureSorted(c, focus);
                    membership = s.sortedRows[focus];
                }
                else if (t.first <= c.records.size() && t.count <= c.records.size() - t.first)
                {
                    for (uint32_t i = 0; i < t.count; ++i) membership.push_back(t.first + i);
                    browse::SortByLabel(c.records, membership);
                }
                membership.erase(std::remove_if(membership.begin(), membership.end(), [&](uint32_t id) {
                    const auto& r = c.records[id];
                    if (decodedOnly && r.status != Status::Decoded) return true;
                    if (crewOnly && !IsCrew(c, r)) return true;
                    if (housesOnly && !HouseMatch(r)) return true;
                    if (newOnly && r.origin != dlc::Origin::NewInDlc) return true;
                    if (houseFlagsOnly && !HouseFlagMatch(r)) return true;
                    if (seaGimmicksOnly && !SeaGimmickMatch(r)) return true;
                    if (preset != ItemPreset::None && !MatchesPreset(r, preset)) return true;
                    if (groupFilter != None && !MemberOf(r, groupFilter)) return true;
                    if (tokenOnly && !IsShipUnlockToken(r)) return true;
                    return false;
                }), membership.end());
                if (!membership.empty()) ranges.push_back({Kind::Record, 0, total += membership.size(), &membership});
                break;
            }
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
        // The ship-token list is a fixed filtered view, rendered from its own
        // page so Back from a record returns to it, not to the tab root.
        Page shipTokens{Screen::Results, None};
        const Catalog* data = nullptr;

        void Invalidate()
        {
            trail.clear();
            summary = {};
            data = nullptr;
            shipTokens = Page(Screen::Results, None);
            tokenCount = 0;
            tokensReady = false;
            ClearBulkPlans();
            bulkWasActive = false;
            itemTypeCache.clear();
            typeCacheCursor = 0;
            typeCacheTotal = 0;
            liveRegisteredCount = 0;
            liveCachedCount = 0;
            liveGrantableCount = 0;
            liveNewGrantableCount = 0;
            typeCacheGeneration = 0;
            typeCacheWorld = 0;
            typeCacheReady = false;
            typeCacheComplete = false;
            categoryGroups.clear();
            houseGroups.clear();
            groupsReady = false;
            crewCount = 0;
            crewReady = false;
            itemProbeRecord = None;
            itemProbe = {};
            itemLiveName[0] = '\0';
            itemProbeWorld = 0;
            itemProbeGeneration = 0;
            runtimeLastCheck = 0;
            runtimeInfo = {};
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

        struct ListOptions
        {
            uint32_t table = None, group = None;
            bool crew = false, houses = false, decoded = false;
            bool newOnly = false, houseFlags = false, seaGimmicks = false;
            ItemPreset preset = ItemPreset::None;
            bool spawnMode = false;
        };

        // Page creation separate from row drawing: category, preview and plain
        // rows all end here, with the same unique id and trail bookkeeping.
        void CreatePage(const char* id, const char* title, Screen type, uint32_t owner,
                        View view, const ListOptions& options)
        {
            auto& child = trail.emplace_back(type, owner);
            child.list.view = view;
            child.list.tableFilter = options.table;
            child.list.groupFilter = options.group;
            child.list.crewOnly = options.crew;
            child.list.housesOnly = options.houses;
            child.list.decodedOnly = options.decoded;
            child.list.newOnly = options.newOnly;
            child.list.houseFlagsOnly = options.houseFlags;
            child.list.seaGimmicksOnly = options.seaGimmicks;
            child.list.preset = options.preset;
            child.list.spawnMode = options.spawnMode;
            Short(child.id, id);
            Short(child.title, title);
            ui::ResetMenu(child.id);
        }

        // Depth, not object ID, owns framework selection. A cycle A -> B -> A
        // therefore has three independent selections and normal Back behavior.
        void Open(const char* label, const char* desc, Screen type, uint32_t owner = None,
                  View view = View::Search, const char* icon = nullptr, const char* title = nullptr,
                  const char* preview = nullptr, const char* subtitle = nullptr,
                  const ListOptions& options = {})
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
            bool activated = false;
            if (preview)
                activated = ui::OptionItemWithSubtitle(caption, preview, icon ? icon : "", subtitle, hint);
            else if (icon)
                activated = ui::SubmenuItem(caption, icon, id, hint);
            else
                activated = ui::Submenu(caption, id, hint);
            if (!activated) return;
            if (preview) ui::PushMenu(id, caption);
            CreatePage(id, title ? title : caption, type, owner, view, options);
        }

        void OpenCategory(const char* label, ui::CategoryIcon category, const char* desc,
                          View view, const ListOptions& options, const char* title = nullptr)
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
            if (!ui::OptionCategory(caption, category, hint)) return;
            ui::PushMenu(id, caption);
            CreatePage(id, title ? title : caption, Screen::Results, 0, view, options);
        }

        void Browse(const char* label, const char* hint, View view, uint32_t owner = None)
        {
            Open(label, hint, Screen::Results, owner, view);
        }

        uint32_t TableIndex(Text name) const
        {
            for (uint32_t i = 0; i < data->tables.size(); ++i)
                if (Text(data->tables[i].name) == name) return i;
            return None;
        }

        size_t TableCount(Text name) const
        {
            const uint32_t index = TableIndex(name);
            return index == None ? 0 : data->tables[index].count;
        }

        size_t TableNewCount(Text name) const
        {
            const uint32_t index = TableIndex(name);
            return index == None ? 0 : data->tables[index].newCount;
        }

        const char* PackageFolder(uint16_t idx) const
        {
            return idx < data->packages.size() && !data->packages[idx].folder.empty()
                ? data->packages[idx].folder.c_str() : "dlc_01";
        }

        uint64_t loggedGeneration = 0;
        ULONGLONG runtimeLastCheck = 0;
        game::Inventory::LiveDlcRuntimeInfo runtimeInfo{};

        void RefreshRuntimeInfo(bool force = false)
        {
            const ULONGLONG now = GetTickCount64();
            if (!force && runtimeLastCheck && now - runtimeLastCheck < 1000) return;
            runtimeLastCheck = now;
            runtimeInfo = game::Inventory::GetLiveDlcRuntimeInfo();
        }

        void ShowOrigin()
        {
            RefreshRuntimeInfo();
            if (!data->packages.empty())
            {
                std::string pkgList;
                for (size_t i = 0; i < data->packages.size(); ++i)
                {
                    if (i) pkgList += ", ";
                    pkgList += data->packages[i].folder;
                    if (!data->packages[i].appId.empty())
                    {
                        pkgList += " (AppID ";
                        pkgList += data->packages[i].appId;
                        pkgList += ")";
                    }
                }
                Info(LOC("Dataset"), pkgList, LOC("Discovered DLC package folder and metadata from disk."));
            }
            else
            {
                ui::InfoRow(LOC("Dataset"), "dlc_01", LOC("Files on disk do not establish ownership or activation."));
            }
            ui::InfoRow(LOC("Base diff"),
                        data->baseDiffReady ? LOC("Verified against base 0008") : LOC("Unavailable"),
                        LOC("Compares DLC keys against base 0008 headers to identify DLC-new rows."));
            if (runtimeInfo.itemTableReady)
            {
                char buf[96];
                snprintf(buf, sizeof(buf), "%u (%u %s)", runtimeInfo.itemTableRows,
                         runtimeInfo.itemTableCachedRows, LOC("cached"));
                ui::InfoRow(LOC("Live ItemInfo"), buf,
                            LOC("Live rows in the running game's ItemInfo table vs currently cached rows in RAM."));
                ui::InfoRow(LOC("Lazy row loader"),
                            runtimeInfo.lazyLoaderReady ? LOC("Ready") : LOC("Unavailable"),
                            LOC("Allows the game thread to materialize unseen DLC ItemInfo rows on demand."));
            }
            else
            {
                ui::InfoRow(LOC("Loaded state"), LOC("Waiting for game world"),
                            LOC("Live game tables resolve after loading into a save."));
            }
            if (runtimeInfo.gvTableReady)
                Number(LOC("Live GV table"), runtimeInfo.gvTableRows,
                       LOC("Rows in the live GamePlayVariableInfo definition table."));
        }

        // Native item groups with at least one resolved member, plus the
        // categories that read as housing/camp content. Presentation only.
        std::vector<uint32_t> categoryGroups, houseGroups;
        bool groupsReady = false;
        std::string labelScratch;

        void BuildGroups()
        {
            if (groupsReady) return;
            groupsReady = true;
            for (uint32_t id = 0; id < data->records.size(); ++id)
            {
                const auto& r = data->records[id];
                if (TableName(*data, r) != "itemgroupinfo") continue;
                const char* order = FieldValue(r, "Order");
                if (!order || !*order) continue;
                unsigned n = 0;
                const char* end = order + strlen(order);
                const auto result = std::from_chars(order, end, n);
                if (result.ec != std::errc{} || result.ptr != end || n <= 5) continue;
                const bool member = std::any_of(r.detail.refs.begin(), r.detail.refs.end(), [&](const Reference& ref) {
                    return ref.label == "Member" && ref.table == "iteminfo" && Resolved(*data, ref);
                });
                if (member) categoryGroups.push_back(id);
            }
            browse::SortByLabel(data->records, categoryGroups);
            for (const auto& r : data->records)
            {
                if (TableName(*data, r) != "iteminfo" || !HouseMatch(r)) continue;
                if (r.detail.categoryGroup == None) continue;
                if (std::find(houseGroups.begin(), houseGroups.end(), r.detail.categoryGroup) == houseGroups.end())
                    houseGroups.push_back(r.detail.categoryGroup);
            }
            browse::SortByLabel(data->records, houseGroups);
        }

        size_t MemberCount(const Record& group) const
        {
            return static_cast<size_t>(std::count_if(group.detail.refs.begin(), group.detail.refs.end(),
                [&](const Reference& ref) { return ref.label == "Member" && ref.table == "iteminfo" && Resolved(*data, ref); }));
        }

        size_t crewCount = 0;
        bool crewReady = false;

        size_t CrewCount()
        {
            if (crewReady) return crewCount;
            crewReady = true;
            const uint32_t index = TableIndex("characterinfo");
            if (index == None) return crewCount;
            const auto& t = data->tables[index];
            if (t.first > data->records.size() || t.count > data->records.size() - t.first) return crewCount;
            for (uint32_t i = 0; i < t.count; ++i)
                if (IsCrew(*data, data->records[t.first + i])) ++crewCount;
            return crewCount;
        }

        size_t tokenCount = 0;
        bool tokensReady = false;

        size_t TokenCount()
        {
            if (tokensReady) return tokenCount;
            tokensReady = true;
            const uint32_t index = TableIndex("iteminfo");
            if (index == None) return tokenCount;
            const auto& t = data->tables[index];
            if (t.first > data->records.size() || t.count > data->records.size() - t.first) return tokenCount;
            for (uint32_t i = 0; i < t.count; ++i)
                if (IsShipUnlockToken(data->records[t.first + i])) ++tokenCount;
            return tokenCount;
        }

        // Live item-table probe for one DLC item definition. Cached per
        // record + controlled world; read-only and never invokes engine loaders.
        uint32_t itemProbeRecord = None;
        dlc::ItemAction itemProbe{};
        char itemLiveName[128]{};
        uintptr_t itemProbeWorld = 0;
        uint64_t itemProbeGeneration = 0;

        const dlc::ItemAction& ProbeRecordItem(uint32_t id, const Record& r)
        {
            const uintptr_t world = game::Player::GetControlledOwner();
            if (itemProbeRecord == id && itemProbeWorld == world && itemProbeGeneration == generation)
                return itemProbe;
            itemProbeRecord = id;
            itemProbeWorld = world;
            itemProbeGeneration = generation;
            itemProbe = dlc::ProbeItem(r, true);
            itemLiveName[0] = '\0';
            if (itemProbe.cached && itemProbe.typeId)
                dlc::ResolveLiveItemName(itemProbe.typeId, itemLiveName, sizeof(itemLiveName));
            return itemProbe;
        }

        // --- Bulk grants & Curated Kits --------------------------------------
        // Every id comes from the live item table; the archive only supplies the
        // authored key. The type cache builds incrementally across frames within
        // the frame budget so opening Cheats or Spawners never stalls frames.
        enum class BulkKind : size_t
        {
            ShipKitAll = 0,
            ShipUpgrades,
            DivingKit,
            DlcGearKit,
            HousingKit,
            AllEntitlementRewards,
            AbyssAndTreasures,
            ShipTokens,
            PermanentTokens,
            NewDlcItems,
            AllItems,
            GroupItems,
            PackItems,
            Count
        };

        struct BulkPlan
        {
            std::vector<uint16_t> ids;
            size_t candidates = 0;
            bool ready = false;
            uint64_t generation = 0;
            uintptr_t world = 0;
            uint32_t group = None;
        };

        std::array<BulkPlan, size_t(BulkKind::Count)> bulkPlans{};
        bool bulkWasActive = false;

        void ClearBulkPlans()
        {
            for (auto& p : bulkPlans) p = {};
        }

        struct LiveCacheEntry
        {
            uint16_t typeId = 0;
            uint8_t  flags = 0; // bit 0: registered, bit 1: cached, bit 2: grantable
        };
        std::vector<LiveCacheEntry> itemTypeCache;
        uint32_t typeCacheCursor = 0, typeCacheTotal = 0;
        size_t liveRegisteredCount = 0, liveCachedCount = 0, liveGrantableCount = 0, liveNewGrantableCount = 0;
        uint64_t typeCacheGeneration = 0;
        uintptr_t typeCacheWorld = 0;
        bool typeCacheReady = false;
        bool typeCacheComplete = false;

        void ResetTypeCache()
        {
            itemTypeCache.clear();
            typeCacheCursor = 0;
            typeCacheTotal = 0;
            liveRegisteredCount = 0;
            liveCachedCount = 0;
            liveGrantableCount = 0;
            liveNewGrantableCount = 0;
            typeCacheReady = false;
            typeCacheComplete = false;
            ClearBulkPlans();
        }

        void AdvanceTypeCache(Budget& budget)
        {
            const uintptr_t world = game::Player::GetControlledOwner();
            if (!typeCacheReady || typeCacheGeneration != generation || typeCacheWorld != world ||
                itemTypeCache.size() != data->records.size())
            {
                ResetTypeCache();
                typeCacheReady = true;
                typeCacheGeneration = generation;
                typeCacheWorld = world;
                itemTypeCache.assign(data->records.size(), {});
                const uint32_t index = TableIndex("iteminfo");
                if (index == None) { typeCacheComplete = true; return; }
                const auto& t = data->tables[index];
                if (t.first > data->records.size() || t.count > data->records.size() - t.first)
                {
                    typeCacheComplete = true;
                    return;
                }
                typeCacheTotal = t.count;
            }
            if (typeCacheComplete) return;
            const uint32_t index = TableIndex("iteminfo");
            if (index == None) { typeCacheComplete = true; return; }
            const auto& t = data->tables[index];
            while (typeCacheCursor < typeCacheTotal && budget.More())
            {
                const uint32_t recId = t.first + typeCacheCursor++;
                const auto& r = data->records[recId];
                if (r.name.empty()) continue;
                const auto live = game::Inventory::ProbeLiveItemByKey(r.name.c_str(), false);
                LiveCacheEntry e{};
                if (live.registered && live.typeId)
                {
                    e.typeId = live.typeId;
                    e.flags |= 1u;
                    ++liveRegisteredCount;
                    if (live.cached) { e.flags |= 2u; ++liveCachedCount; }
                    if (live.cached || live.canLazyLoad)
                    {
                        e.flags |= 4u;
                        ++liveGrantableCount;
                        if (r.origin == dlc::Origin::NewInDlc) ++liveNewGrantableCount;
                    }
                }
                itemTypeCache[recId] = e;
            }
            if (typeCacheCursor >= typeCacheTotal)
            {
                typeCacheComplete = true;
                ClearBulkPlans();
            }
        }

        bool InventoryLocked() const
        {
            return !game::Inventory::Ready() || !game::Inventory::EditsPersist();
        }

        bool BulkMatch(const Record& r, BulkKind kind, uint32_t group) const
        {
            if (TableName(*data, r) != "iteminfo") return false;
            switch (kind)
            {
            case BulkKind::ShipKitAll:         return MatchesPreset(r, ItemPreset::ShipKitAll);
            case BulkKind::ShipUpgrades:       return MatchesPreset(r, ItemPreset::ShipUpgrades);
            case BulkKind::DivingKit:          return MatchesPreset(r, ItemPreset::DivingKit);
            case BulkKind::DlcGearKit:         return MatchesPreset(r, ItemPreset::DlcGearKit);
            case BulkKind::HousingKit:         return MatchesPreset(r, ItemPreset::HousingKit);
            case BulkKind::AbyssAndTreasures:  return MatchesPreset(r, ItemPreset::AbyssAndTreasures);
            case BulkKind::ShipTokens:         return IsShipUnlockToken(r);
            case BulkKind::PermanentTokens:    return IsPermanentUnlockToken(r);
            case BulkKind::NewDlcItems:        return r.origin == dlc::Origin::NewInDlc;
            case BulkKind::AllItems:           return true;
            case BulkKind::GroupItems:         return group != None && MemberOf(r, group);
            default:                           return false;
            }
        }

        void BuildPlan(BulkPlan& plan, BulkKind kind, uint32_t group)
        {
            plan = {};
            plan.ready = true;
            plan.generation = generation;
            plan.world = game::Player::GetControlledOwner();
            plan.group = group;
            if (kind == BulkKind::AllEntitlementRewards)
            {
                const uint32_t entTbl = TableIndex("entitlementinfo");
                if (entTbl == None) return;
                const auto& et = data->tables[entTbl];
                if (et.first > data->records.size() || et.count > data->records.size() - et.first) return;
                std::vector<uint32_t> recIds;
                for (uint32_t i = 0; i < et.count; ++i)
                    CollectPackItems(*data, et.first + i, recIds);
                plan.candidates = recIds.size();
                for (uint32_t id : recIds)
                {
                    if (id < itemTypeCache.size() && (itemTypeCache[id].flags & 4u) && itemTypeCache[id].typeId)
                        plan.ids.push_back(itemTypeCache[id].typeId);
                }
            }
            else if (kind == BulkKind::PackItems)
            {
                std::vector<uint32_t> recIds;
                CollectPackItems(*data, group, recIds);
                plan.candidates = recIds.size();
                for (uint32_t id : recIds)
                {
                    if (id < itemTypeCache.size() && (itemTypeCache[id].flags & 4u) && itemTypeCache[id].typeId)
                        plan.ids.push_back(itemTypeCache[id].typeId);
                }
            }
            else
            {
                const uint32_t index = TableIndex("iteminfo");
                if (index == None) return;
                const auto& t = data->tables[index];
                if (t.first > data->records.size() || t.count > data->records.size() - t.first) return;
                plan.ids.reserve(t.count / 8 + 8);
                for (uint32_t i = 0; i < t.count; ++i)
                {
                    const auto& r = data->records[t.first + i];
                    if (r.name.empty() || !BulkMatch(r, kind, group)) continue;
                    ++plan.candidates;
                    const auto& e = itemTypeCache[t.first + i];
                    if ((e.flags & 4u) && e.typeId) plan.ids.push_back(e.typeId);
                }
            }
            std::sort(plan.ids.begin(), plan.ids.end());
            plan.ids.erase(std::unique(plan.ids.begin(), plan.ids.end()), plan.ids.end());
        }

        BulkPlan& EnsurePlan(BulkKind kind, uint32_t group = None)
        {
            BulkPlan& plan = bulkPlans[size_t(kind)];
            const uintptr_t world = game::Player::GetControlledOwner();
            if (plan.ready && plan.generation == generation && plan.world == world && plan.group == group) return plan;
            BuildPlan(plan, kind, group);
            return plan;
        }

        bool StartBulk(const BulkPlan& plan)
        {
            if (plan.ids.empty()) return false;
            return game::Inventory::AddItemsBulk(plan.ids.data(), static_cast<int>(plan.ids.size()), 1);
        }

        void BulkRow(const char* label, BulkKind kind, const char* icon, const char* desc,
                     uint32_t group = None)
        {
            if (InventoryLocked())
            {
                ui::InfoRow(label, LOC("Unavailable"), LOC("Adding is locked until your save finishes loading."));
                return;
            }
            if (!typeCacheComplete)
            {
                ui::InfoRow(label, LOC("Scanning..."), LOC("Resolving live DLC item keys incrementally."));
                return;
            }
            const BulkPlan& plan = EnsurePlan(kind, group);
            char full[192];
            snprintf(full, sizeof(full), "%s  (%zu / %zu)", label, plan.ids.size(), plan.candidates);
            if (plan.ids.empty())
            {
                ui::InfoRow(full, LOC("Unavailable"),
                    LOC("No resolved item ids for this selection in the live item table."));
                return;
            }
            const bool clicked = (icon && icon[0]) ? ui::OptionItem(full, icon, desc) : ui::Option(full, desc);
            if (!clicked) return;
            if (StartBulk(plan))
                ui::Toast(LOC("Adding %d of each - %d items..."), 1, static_cast<int>(plan.ids.size()));
            else
                ui::Toast(LOC("Still adding the last batch - let it finish first"));
        }

        // Instant spawner row for any iteminfo record: real icon, live in-game
        // localized name (when cached), side preview card, inline qty stepper,
        // and 1-click spawn straight to inventory.
        void QuickSpawnRow(uint32_t id, const char* prefix = nullptr)
        {
            if (id >= data->records.size()) return;
            const auto& r = data->records[id];
            const Text table = TableName(*data, r);
            if (table != "iteminfo") { RecordRow(id, prefix); return; }

            const char* icon = RecordIcon(*data, r);
            char liveName[128]{};
            uint16_t cachedTypeId = 0;
            bool cachedGrantable = false;
            if (typeCacheReady && id < itemTypeCache.size())
            {
                const auto& e = itemTypeCache[id];
                if (e.typeId && (e.flags & 4u)) { cachedTypeId = e.typeId; cachedGrantable = true; }
                if (e.typeId && (e.flags & 2u)) dlc::ResolveLiveItemName(e.typeId, liveName, sizeof(liveName));
            }
            auto& display = displayScratch;
            if (!liveName[0]) browse::RowLabel(display, *data, r, table);
            const char* baseName = liveName[0] ? liveName :
                                   (display.empty() ? LOC("Unnamed entry") : display.c_str());

            char label[160], desc[360];
            if (prefix && prefix[0]) snprintf(label, sizeof(label), "%s: %s", prefix, baseName);
            else Short(label, baseName);

            const bool locked = InventoryLocked();
            if (locked)
            {
                snprintf(desc, sizeof(desc), "%s  |  %s",
                         LOC("Adding is locked until your save finishes loading."), r.name.c_str());
            }
            else if (typeCacheComplete && !cachedGrantable)
            {
                snprintf(desc, sizeof(desc), "%s  |  %s",
                         LOC("No live item id for this key"), r.name.c_str());
            }
            else
            {
                snprintf(desc, sizeof(desc), "%s  |  %s%s%s",
                         LOC("Press Enter to spawn, Left/Right to set quantity."),
                         r.origin == dlc::Origin::NewInDlc ? "[DLC] " : "",
                         r.name.c_str(),
                         r.detail.categoryLabel.empty() ? "" : ("  |  " + r.detail.categoryLabel).c_str());
            }

            const bool rowLocked = locked || (typeCacheComplete && !cachedGrantable);
            const long long qty = ui::ItemAddRow(label, icon, static_cast<unsigned long long>(r.key), rowLocked, desc);
            if (rowLocked || qty <= 0) return;

            bool ok = false;
            if (cachedGrantable && cachedTypeId)
                ok = game::Inventory::AddItem(cachedTypeId, qty);
            else
                ok = dlc::GrantItem(r, qty);

            if (ok) ui::Toast(LOC("Adding %lld x %s..."), qty, baseName);
            else ui::Toast(LOC("Could not add %s"), baseName);
        }

        size_t PresetCount(ItemPreset preset) const
        {
            const uint32_t index = TableIndex("iteminfo");
            if (index == None) return 0;
            const auto& t = data->tables[index];
            if (t.first > data->records.size() || t.count > data->records.size() - t.first) return 0;
            size_t n = 0;
            for (uint32_t i = 0; i < t.count; ++i)
                if (MatchesPreset(data->records[t.first + i], preset)) ++n;
            return n;
        }

        void BulkProgress()
        {
            const auto b = game::Inventory::BulkAddStatus();
            if (b.active || b.failed > 0)
            {
                char value[64];
                snprintf(value, sizeof(value), "%d / %d", b.added, b.total);
                ui::InfoRow(LOC("Bulk add progress"), value);
                if (b.failed)
                {
                    snprintf(value, sizeof(value), "%d", b.failed);
                    ui::InfoRow(LOC("Failed"), value);
                }
            }
            if (bulkWasActive && !b.active)
            {
                if (b.failed) ui::Toast(LOC("Added %d items, some failed"), b.added);
                else ui::Toast(LOC("Added %d items"), b.added);
            }
            bulkWasActive = b.active;
        }

        void CheatsPage(Budget& budget)
        {
            ui::ListJump();
            BulkProgress();
            if (!InventoryLocked())
            {
                AdvanceTypeCache(budget);
                if (!typeCacheComplete)
                    Ratio(LOC("Scanning live item table"), typeCacheCursor, typeCacheTotal,
                          LOC("Probing live ItemInfo keys incrementally without stalling frames."));
                else
                {
                    char stat[96];
                    snprintf(stat, sizeof(stat), "%zu %s  (%zu %s)", liveGrantableCount, LOC("ready"),
                             liveCachedCount, LOC("cached"));
                    ui::InfoRow(LOC("Live DLC item scan"), stat,
                                LOC("Items resolved in the running game's ItemInfo table (cached + lazy-loadable)."));
                }
            }
            BulkRow(LOC("Unlock all ships & blueprints"), BulkKind::ShipKitAll,
                    "ItemIcon_ItemGroup_equip_ship",
                    LOC("Grants Panokseon I-II, Turtle Ship I-IV essences, Ghost/Monster ship blueprints and Ship Teleporter."));
            BulkRow(LOC("Grant ship cannons, sails & upgrades"), BulkKind::ShipUpgrades,
                    "ItemIcon_ItemGroup_enchant",
                    LOC("Grants all DLC ship equipment, cannons, sails, bow/stern decors, anchors and craft recipes."));
            BulkRow(LOC("Grant diving suit & underwater kit"), BulkKind::DivingKit,
                    "ItemIcon_ItemGroup_equip_backpack",
                    LOC("Grants Diving Plate Armor 1-4, Propulsion Jetpacks, Underwater Scooter Capsule, Breath Elixir and pet diving suits."));
            BulkRow(LOC("Grant DLC weapons, armor & jetpacks"), BulkKind::DlcGearKit,
                    "ItemIcon_ItemGroup_armor",
                    LOC("Grants all DLC-new weapons, shields, armor, rocket/machinegun backpacks, mount amulets and WarRobot Mk IV."));
            BulkRow(LOC("Grant housing & camp builder kit"), BulkKind::HousingKit,
                    "ItemIcon_ItemGroup_collection",
                    LOC("Grants Housing Construction Recipe Books, camp management rewards and furniture permits."));
            BulkRow(LOC("Claim all DLC & edition bonus packs"), BulkKind::AllEntitlementRewards,
                    "ItemIcon_ItemGroup_etc_quest_equip_special_boss",
                    LOC("Grants every reward item from DLC01 Bonus, Ultimate, Deluxe, Pre-Order, Exclusive, Twitch and BiliBili packs."));
            BulkRow(LOC("Grant DLC Abyss gear & ocean treasures"), BulkKind::AbyssAndTreasures,
                    "ItemIcon_ItemGroup_abyssgear",
                    LOC("Grants all DLC Abyss Gear skills, Sealed Ocean Artifacts, 40 Ocean Treasure Maps and Breath Stat Elixir."));
            BulkRow(LOC("Grant all permanent unlock tokens"), BulkKind::PermanentTokens,
                    "ItemIcon_ItemGroup_etc_key",
                    LOC("Grants Inventory Expansions 1-4, Pet Slot Expansions, Bank/Furniture Permits, Licenses and Ship Essences."));
            if (data->baseDiffReady && TableNewCount("iteminfo") > 0)
            {
                BulkRow(LOC("Add DLC-new items only"), BulkKind::NewDlcItems,
                        "ItemIcon_ItemGroup_goods",
                        LOC("Adds every item newly introduced in the DLC archive (excluding base-shared items)."));
            }
            BulkRow(LOC("Add all archive items"), BulkKind::AllItems,
                    "ItemIcon_ItemGroup_bag",
                    LOC("Adds every resolved item in the DLC archive through the game's native inventory path."));
            const uint32_t groups = TableIndex("itemgroupinfo");
            if (groups != None)
                Open(LOC("Add all items in a group"), LOC("Open an item group to grant all of its members."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_book", nullptr, nullptr, nullptr,
                     {groups, None, false, false, false});
            if (ui::OptionItem(LOC("Refresh"), "ItemIcon_ItemGroup_abyssgear",
                               LOC("Re-scan the live item table and refresh inventory state.")))
            {
                ResetTypeCache();
                RefreshRuntimeInfo(true);
                game::Inventory::ForceRefresh();
            }
        }

        static const char* UnlockReason(Text table)
        {
            if (table == "vehicleinfo") return LOC("Direct actor spawn is VM-protected; use matching ship tokens/capsules above when available.");
            if (table == "characterinfo") return LOC("No native recruiter writer for character definitions in this build.");
            if (table == "regioninfo") return LOC("Use Travel -> Fast Travel -> DLC: Sea, Islands & Camps to warp to live world waypoints.");
            if (table == "houseinfo" || table == "housingobjectinfo" || table == "housingobjectgroupinfo")
                return LOC("House unlock flags live in save variables; grant Housing Recipe Books & furniture in Houses & Camps.");
            if (table == "gameplayvariableinfo")
                return LOC("Live gameplay-variable write path is unverified in this build; read-only.");
            if (table == "questinfo" || table == "questgroupinfo" || table == "questgaugeinfo")
                return LOC("No quest-state writer is exposed in this build.");
            return LOC("No native writer for this record type in this build.");
        }

        void RecordActions(Page& p, Budget& budget)
        {
            const auto& r = data->records[p.owner];
            const Text table = TableName(*data, r);
            if (table == "itemgroupinfo")
            {
                if (InventoryLocked())
                {
                    ui::InfoRow(LOC("Add all items in this group"), LOC("Unavailable"),
                                LOC("Adding is locked until your save finishes loading."));
                    return;
                }
                AdvanceTypeCache(budget);
                if (!typeCacheComplete)
                {
                    Ratio(LOC("Scanning live item table"), typeCacheCursor, typeCacheTotal);
                    return;
                }
                BulkRow(LOC("Add all items in this group"), BulkKind::GroupItems, RecordIcon(*data, r),
                        LOC("Adds all resolved items belonging to this native group."), p.owner);
                return;
            }
            if (table == "entitlementinfo" || table == "dropsetinfo")
            {
                std::vector<uint32_t> packItems;
                CollectPackItems(*data, p.owner, packItems);
                if (!packItems.empty())
                {
                    BulkProgress();
                    if (!InventoryLocked()) AdvanceTypeCache(budget);
                    BulkRow(LOC("Claim all rewards in this pack"), BulkKind::PackItems, RecordIcon(*data, r),
                            LOC("Grants every reward item in this pack straight into your inventory."), p.owner);
                    for (size_t i = 0; i < packItems.size() && i < 24; ++i)
                        QuickSpawnRow(packItems[i]);
                }
                else
                {
                    ui::InfoRow(LOC("Claim pack"), LOC("Unavailable"),
                                LOC("No direct reward item links decoded for this entry."));
                }
                return;
            }
            if (table == "vehicleinfo")
            {
                std::vector<uint32_t> related;
                CollectVehicleItems(*data, TableIndex("iteminfo"), r, related);
                if (!related.empty())
                {
                    if (!InventoryLocked()) AdvanceTypeCache(budget);
                    ui::InfoRow(LOC("Related unlock items"), LOC("Spawn below"),
                                LOC("Press Enter on any token, blueprint or capsule below to spawn it into your inventory."));
                    for (uint32_t itemId : related)
                        QuickSpawnRow(itemId);
                }
                else
                {
                    ui::InfoRow(LOC("Unlock"), LOC("Unavailable"), UnlockReason(table));
                }
                return;
            }
            if (table != "iteminfo")
            {
                return;
            }
            const auto& action = ProbeRecordItem(p.owner, r);
            auto& display = labelScratch;
            browse::RowLabel(display, *data, r, table);
            const char* name = itemLiveName[0] ? itemLiveName :
                               (display.empty() ? LOC("Unnamed entry") : display.c_str());

            const bool locked = InventoryLocked();
            const char* icon = RecordIcon(*data, r);
            if (!locked && action.gate != Gate::Ready)
            {
                ui::InfoRow(LOC("Add to inventory"), LOC("Unavailable"), LOC(GateReason(action.gate)));
            }
            else
            {
                const long long n = ui::ItemAddRow(name, icon, static_cast<unsigned long long>(r.key), locked,
                    locked ? LOC("Adding is locked until your save finishes loading.") :
                             LOC("Press Enter to spawn into inventory, Left/Right to choose quantity."));
                if (!locked && n > 0)
                {
                    if (dlc::GrantItem(r, n))
                        ui::Toast(LOC("Adding %lld x %s..."), n, name);
                    else
                        ui::Toast(LOC("Could not add %s"), name);
                }
            }

            // Direct Equip (bypass quest & progression lock) if this item fits
            // one of the active character's currently equipped slots.
            if (!locked && action.typeId && game::Equipment::Ready())
            {
                const int slots = game::Equipment::SlotCount();
                for (int s = 0; s < slots; ++s)
                {
                    game::Equipment::SlotInfo si{};
                    if (!game::Equipment::GetSlot(s, &si)) continue;
                    if (!game::Equipment::IsItemForSlot(si.tag, action.typeId, name, r.name.c_str())) continue;
                    char eqLabel[128];
                    snprintf(eqLabel, sizeof(eqLabel), "%s (%s)", LOC("Equip directly"), si.slotName);
                    if (ui::OptionItem(eqLabel, icon, LOC("Equip to active slot - bypasses quest & class lock")))
                    {
                        if (game::Equipment::EquipItemToSlot(si.tag, action.typeId, 0, &si))
                            ui::Toast(LOC("Equipped %s!"), name);
                        else
                            ui::Toast(LOC("Could not equip item"));
                    }
                    break;
                }
            }

            // Compact live diagnostics right below the action controls
            if (action.registered)
            {
                char liveBuf[96];
                if (action.cached)
                    snprintf(liveBuf, sizeof(liveBuf), "%s (#%u)", LOC("Loaded in RAM"), action.typeId);
                else if (action.canLazyLoad)
                    snprintf(liveBuf, sizeof(liveBuf), "%s (#%u)", LOC("Registered (lazy-load)"), action.typeId);
                else
                    snprintf(liveBuf, sizeof(liveBuf), "%s (#%u)", LOC("Registered (unloaded)"), action.typeId);
                ui::InfoRow(LOC("Live table"), liveBuf,
                            LOC("Live ItemInfo row resolved from the running game's authored-key registry."));
                ui::InfoRow(LOC("Owned"), action.owned ? LOC("Yes") : LOC("No"),
                            LOC("Whether this item currently exists in any inventory storage."));
            }
            else if (game::Inventory::Ready())
            {
                ui::InfoRow(LOC("Live table"), LOC("Not registered"),
                            LOC("This authored key is not present in the running game's live ItemInfo registry."));
            }
        }

        void Filters(Page& p)
        {
            auto& l = p.list;
            // Mod lists carry a search box only. Definition/kind/group and
            // readability controls live in Catalog & Sources.
            if (l.view == View::Definition || (l.view >= View::Diving && l.view <= View::Cannon))
            {
                const bool changed = ui::Search(l.query, sizeof(l.query),
                    l.view == View::Definition ? LOC("Search names or tables. Use #123 for an exact record key.") :
                    LOC("Name matches only, not verified gameplay parameters."), true);
                if (changed || p.fresh) { l.Source(*data, summary, p.owner); p.fresh = false; }
                return;
            }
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
            if (l.view != View::Links && l.view != View::Incoming)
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
            const Text table = TableName(*data, r);
            const char* icon = RecordIcon(*data, r);
            char liveName[128]{};
            if (table == "iteminfo" && typeCacheReady && id < itemTypeCache.size())
            {
                const auto& e = itemTypeCache[id];
                if (e.typeId && (e.flags & 2u))
                    dlc::ResolveLiveItemName(e.typeId, liveName, sizeof(liveName));
            }
            auto& display = displayScratch;
            if (!liveName[0]) browse::RowLabel(display, *data, r, table);
            const Text shown = liveName[0] ? Text(liveName) :
                               (display.empty() ? Text(LOC("Unnamed entry")) : Text(display));
            char name[128], label[224], desc[460];
            Short(name, shown);
            if (relation) snprintf(label, sizeof(label), "%s: %s", relation, name);
            else if (table == "entitlementinfo" || table == "dropsetinfo")
            {
                std::vector<uint32_t> items;
                CollectPackItems(*data, id, items);
                if (!items.empty()) snprintf(label, sizeof(label), "%s  (%zu %s)", name, items.size(), LOC("items"));
                else snprintf(label, sizeof(label), "%s", name);
            }
            else snprintf(label, sizeof(label), "%s", name);
            // Raw identity stays in the description; the row reads as a name.
            snprintf(desc, sizeof(desc), "#%llu  |  %.*s  |  %s  |  %s",
                static_cast<unsigned long long>(r.key), int(table.size()), table.data(), StatusName(r.status), r.name.c_str());
            const char* subtitle = table == "iteminfo" && !r.detail.categoryLabel.empty()
                ? r.detail.categoryLabel.c_str() :
                (r.origin == dlc::Origin::NewInDlc ? LOC("New in DLC") : nullptr);
            Open(label, desc, Screen::Record, id, View::Search, icon, name, name, subtitle);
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
            if (h.kind == Kind::Record)
            {
                if (p.list.spawnMode) QuickSpawnRow(h.id);
                else RecordRow(h.id);
            }
            else if (h.kind == Kind::Link) ReferenceRow(data->records[p.owner].detail.refs[h.id]);
            else if (h.kind == Kind::Table)
            {
                const auto& t = data->tables[h.id];
                const char* name = t.name.empty() ? LOC("Unknown table") : t.name.c_str();
                if (t.status == Status::Decoded || t.status == Status::Header)
                    snprintf(label, sizeof(label), "%s  |  %s  (%u)", name, StatusName(t.status), t.count);
                else snprintf(label, sizeof(label), "%s  |  %s", name, StatusName(t.status));
                Open(label, t.reason.empty() ? t.name.c_str() : LOC(t.reason.c_str()), Screen::Table, h.id, View::Search,
                     "ItemIcon_ItemGroup_ETC_Book", LOC("Table"));
            }
            else
            {
                const auto& f = data->files[h.id];
                const size_t slash = f.path.find_last_of("/\\");
                const char* leaf = f.path.c_str() + (slash == std::string::npos ? 0 : slash + 1);
                snprintf(label, sizeof(label), "%s  |  %s", *leaf ? leaf : LOC("Archive entry"), StatusName(f.status));
                Open(label, f.path.c_str(), Screen::File, h.id, View::Search, "ItemIcon_ItemGroup_bag", LOC("Archive entry"));
            }
        }

        int dlcAddAllQty = 1;

        void SpawnAddAll(Page& p)
        {
            auto& l = p.list;
            if (!l.spawnMode || !l.complete || !l.found || l.view != View::Definition) return;
            const bool locked = InventoryLocked() || !typeCacheComplete;
            const char* desc = InventoryLocked() ? LOC("Adding is locked until your save finishes loading.") :
                               !typeCacheComplete ? LOC("Resolving live DLC item keys incrementally.") :
                               LOC("Adds this many of every matching item in this list.");
            if (!ui::IntAction(LOC("Add All"), &dlcAddAllQty, 1, 999999, 1, 1, desc) || locked)
                return;

            std::vector<uint16_t> ids;
            ids.reserve(std::min(l.found, size_t(4096)));
            for (uint32_t id : l.membership)
            {
                if (!l.Match(*data, summary, {Kind::Record, id}, p.owner)) continue;
                if (id < itemTypeCache.size() && (itemTypeCache[id].flags & 4u) && itemTypeCache[id].typeId)
                    ids.push_back(itemTypeCache[id].typeId);
            }
            std::sort(ids.begin(), ids.end());
            ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
            if (ids.empty())
            {
                ui::Toast(LOC("No resolved item ids for this selection in the live item table."));
                return;
            }
            if (game::Inventory::AddItemsBulk(ids.data(), static_cast<int>(ids.size()), dlcAddAllQty))
                ui::Toast(LOC("Adding %d of each - %d items..."), dlcAddAllQty, static_cast<int>(ids.size()));
            else
                ui::Toast(LOC("Still adding the last batch - let it finish first"));
        }

        void List(Page& p, Budget& budget)
        {
            if (p.list.spawnMode && !InventoryLocked()) AdvanceTypeCache(budget);
            if (p.list.spawnMode) BulkProgress();
            Filters(p);
            auto& l = p.list;
            l.Advance(*data, summary, p.owner, budget);
            if (l.complete && l.starts.size() > 1)
            {
                if (Pager(l.page, l.starts.size())) l.SetPage();
            }
            else if (!l.complete) Ratio(LOC("Searching"), l.cursor, l.total);
            l.FillPage(*data, summary, p.owner, budget);
            SpawnAddAll(p);
            if (!l.complete) Number(LOC("Matches"), l.found);
            else if (l.filled < l.targetCount) Ratio(LOC("Preparing page"), l.filled, l.targetCount);
            else if (!l.found)
            {
                ui::InfoRow(LOC("No matches"), LOC("0"), l.total || l.kind ? LOC("Try a different filter or search.") :
                    LOC("No indexed definitions for this selection. Check table readability in Catalog & Sources."));
            }
            else Number(LOC("Matches"), l.found,
                        l.spawnMode ? LOC("Press Enter to spawn directly, Left/Right to change quantity.") :
                        (l.view >= View::Diving && l.view <= View::Cannon ? LOC("Name matches only, not verified gameplay parameters.") : nullptr));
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
            char path[112];
            const char* pkg = PackageFolder(f.packageIdx);
            snprintf(path, sizeof(path), "dlc/%s/%04u/0.pamt", pkg, f.chunk);
            Info(LOC("File index"), path);
            Number(LOC("PAMT entry offset"), f.indexOffset, LOC("Byte offset of the index entry, not the stored payload."));
            snprintf(path, sizeof(path), "dlc/%s/%04u/%u.paz", pkg, f.chunk, f.paz);
            Info(LOC("Archive"), path);
            Number(LOC("PAZ byte offset"), f.offset, LOC("Start of the stored file, not a decoded record offset."));
            Number(LOC("Stored bytes"), f.stored);
            Number(LOC("Declared bytes"), f.size, LOC("Uncompressed size listed by the index. This does not imply decoding succeeded."));
            Number(LOC("Compression code"), f.comp);
            ShowOrigin();
        }

        void TablePage(const Table& t, uint32_t id)
        {
            ui::ListJump();
            Info(LOC("Table"), t.name);
            Readability(t.status, t.reason);
            if (t.status == Status::Decoded || t.status == Status::Header)
            {
                Number(LOC("Header records"), t.count);
                if (data->baseDiffReady)
                    Number(LOC("New in DLC"), t.newCount, LOC("Records whose key does not appear in base 0008."));
            }
            else ui::InfoRow(LOC("Header records"), LOC("Unknown"));
            if (t.count && t.first <= data->records.size() && t.count <= data->records.size() - t.first)
                Browse(LOC("Browse records"), LOC("Search this table by name or numeric key."), View::Rows, id);
            FileLink(LOC("Header file"), t.header);
            FileLink(LOC("Body file"), t.body);
            ShowOrigin();
        }

        void Technical(Page& p)
        {
            const auto& r = data->records[p.owner];
            const auto& fields = r.detail.fields;
            if (fields.size() <= PageSize) ui::ListJump();
            auto& display = displayScratch;
            game::dlc::browse::Display(display, r, TableName(*data, r));
            Info(LOC("Display name"), display.empty() ? Text(LOC("Unnamed entry")) : Text(display));
            if (r.origin != dlc::Origin::Unknown)
                Info(LOC("Origin"), OriginName(r.origin));
            Caption category;
            if (!r.detail.categoryLabel.empty()) Info(LOC("Category"), r.detail.categoryLabel);
            else if (!r.detail.category.empty()) Info(LOC("Category"), Category(TableName(*data, r), r.detail.category, category));
            if (!r.detail.category.empty()) Info(LOC("Authored category"), r.detail.category);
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
            ShowOrigin();
        }

        void Definition(Page& p, Budget& budget)
        {
            const auto& r = data->records[p.owner];
            const auto& d = r.detail;
            const Text table = TableName(*data, r);
            // Skip ListJump on record pages that render ItemAddRow so Left/Right adjusts spawn quantity.
            if (table != "iteminfo" && table != "entitlementinfo" && table != "dropsetinfo" && table != "vehicleinfo")
                ui::ListJump();
            auto& display = displayScratch;
            game::dlc::browse::Display(display, r, table);
            if (table == "iteminfo")
                ProbeRecordItem(p.owner, r);
            const char* liveName = (table == "iteminfo" && itemLiveName[0]) ? itemLiveName : nullptr;
            Caption category;
            const char* categoryText = !d.categoryLabel.empty() ? d.categoryLabel.c_str() :
                d.category.empty() ? "" : Category(table, d.category, category);
            {
                char name[128], categoryName[224];
                if (liveName) Short(name, liveName);
                else if (display.empty()) Short(name, LOC("Unnamed entry"));
                else Short(name, display);
                Short(categoryName, categoryText && *categoryText ? Text(categoryText) : table);
                ui::SetTooltipPreview(name, RecordIcon(*data, r), categoryName);
            }
            // Actions FIRST so every record page feels like a mod menu, not a datasheet.
            RecordActions(p, budget);
            if (liveName) Info(LOC("Display name"), liveName);
            else if (!display.empty()) Info(LOC("Display name"), display);
            else Info(LOC("Display name"), LOC("Unnamed entry"));
            if (r.origin != dlc::Origin::Unknown)
                Info(LOC("Origin"), OriginName(r.origin));
            if (categoryText && *categoryText) Info(LOC("Category"), categoryText);
            Info(LOC("Table"), table);
            if (!r.name.empty()) Info(LOC("Authored name"), r.name);
            Number(LOC("Numeric key"), r.key);
            Readability(r.status, r.reason);
            static constexpr Text preferred[][5] = {
                {"Tier", "Stack limit", "Equipable level", "Max endurance", "Item type"},
                {"Max seats", "Cargo seats", "Max attachments", "Seat configs", ""},
                {"Stations", "Members", "Blocked", "Name token", ""},
                {"Region type", "Town", "Wild", "Non-play zone", "Child regions"},
                {"Quest type", "Quests", "Developer", "Completable", ""},
                {"Quest category", "Repeatable", "Continuous mission", "Playable missions", "Playable stages"},
                {"Gauge type", "Progress rules", "", "", ""},
                {"Floor height", "Placement limit", "Region phases", "Has unlock condition", ""},
                {"Object type", "Placement flags", "Blocked", "", ""},
                {"Members", "Flags", "Blocked", "", ""},
                {"Initial value", "Dev memo", "Blocked", "", ""},
                {"Reward dropsets", "Platform STEAM", "Platform PS5", "Blocked", ""},
                {"Drop groups", "Drop entries", "Blocked", "", ""},
                {"Platform ID", "Blocked", "", "", ""}
            };
            const size_t detailType =
                table == "iteminfo" ? 0 :
                table == "vehicleinfo" ? 1 :
                table == "characterinfo" ? 2 :
                table == "regioninfo" ? 3 :
                table == "questgroupinfo" ? 4 :
                table == "questinfo" ? 5 :
                table == "questgaugeinfo" ? 6 :
                table == "houseinfo" ? 7 :
                table == "housingobjectinfo" ? 8 :
                table == "housingobjectgroupinfo" ? 9 :
                table == "gameplayvariableinfo" ? 10 :
                table == "entitlementinfo" ? 11 :
                table == "dropsetinfo" ? 12 :
                table == "platformachievementinfo" ? 13 : 14;
            size_t fieldCount = 0;
            if (detailType < 14 && r.status == Status::Decoded)
            {
                for (Text wanted : preferred[detailType])
                {
                    if (fieldCount == 4) break;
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

        void LiveCheatsPage()
        {
            State& st = State::Get();
            bool changed = false;
            const bool supported = core::GetGameVersion().revision >= 4014;

            if (!supported)
            {
                ui::InfoRow(LOC("Ocean & Ship Cheats"), LOC("Requires TU 2.07+"),
                            LOC("Verified StatusInfo rows (Breath 27, SwimSpeedRate 16, Ship 54-56, Sink 84) require TU 2.07+."));
                return;
            }

            if (ui::Toggle(LOC("Infinite Breath & Diving"), &st.infBreath,
                           LOC("Locks your underwater Breath gauge to 100% so you can dive forever without drowning.")))
                changed = true;
            if (ui::ToggleFloat(LOC("Super Swim Speed"), &st.swimSpeed, &st.swimSpeedMult,
                                1.0f, 5.0f, 0.25f, 2.5f, "%.2fx",
                                LOC("Multiplies underwater and surface swimming speed via SwimSpeedRate (restores cleanly when off).")))
                changed = true;
            if (ui::Toggle(LOC("Ship God Mode & Unsinkable"), &st.shipGodMode,
                           LOC("Protects your ship and mount HP from cannonballs, reefs and sea monsters, and keeps Sink gauge at 0.")))
                changed = true;
            if (ui::ToggleFloat(LOC("Ship Speed & Turn Boost"), &st.shipSpeed, &st.shipSpeedMult,
                                1.0f, 5.0f, 0.25f, 2.5f, "%.2fx",
                                LOC("Boosts ship speed, acceleration and turning rate in real time while sailing.")))
                changed = true;

            if (changed && st.autoSave)
                Settings::Save();
        }

        void CatalogPage()
        {
            ui::ListJump();
            ui::SubmenuItem(LOC("Vehicles & Crew (Data)"), "ItemIcon_ItemGroup_vehicle_special", "dlc_data_vehicles",
                            LOC("Read-only vehicle definitions, crew stations and DLC-new characters from archive tables."));
            ui::SubmenuItem(LOC("Houses & Camp Flags (Data)"), "ItemIcon_ItemGroup_collection", "dlc_data_houses",
                            LOC("Read-only house definitions, furniture objects and BaseCamp gameplay flags."));
            ui::SubmenuItem(LOC("Regions & Sea (Data)"), "ItemIcon_ItemGroup_etc_treasuremap", "dlc_regions",
                            LOC("Read-only sea regions, islands, shipyards, sea gimmicks and faction nodes (Fast Travel is in Travel tab)."));
            ui::SubmenuItem(LOC("Quests & Achievements (Data)"), "ItemIcon_ItemGroup_etc_quest_memory", "dlc_quests",
                            LOC("Read-only quest definitions, quest groups, gauges and platform achievement tables."));
            const uint32_t gv = TableIndex("gameplayvariableinfo");
            if (gv != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Gameplay Variables"), TableCount("gameplayvariableinfo"));
                Open(label, LOC("Decoded DLC gameplay flags, base camp levels, and house construction states."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_key", nullptr, nullptr, nullptr,
                     {gv, None, false, false, false});
            }
            const uint32_t ent = TableIndex("entitlementinfo");
            if (ent != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Entitlements & Rewards"), TableCount("entitlementinfo"));
                Open(label, LOC("DLC purchase bonuses, drops rewards, platform SKUs and linked reward drop sets."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_quest_equip_special_boss", nullptr, nullptr, nullptr,
                     {ent, None, false, false, false});
            }
            const uint32_t drops = TableIndex("dropsetinfo");
            if (drops != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Drop Sets"), TableCount("dropsetinfo"));
                Open(label, LOC("Decoded drop sets linking entitlements, recipes, items and gameplay variables."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_artifact", nullptr, nullptr, nullptr,
                     {drops, None, false, false, false});
            }
            Open(LOC("Mechanics"), LOC("Grouped name searches only. These matches do not establish gameplay parameters."),
                 Screen::Mechanics, None, View::Search, "ItemIcon_ItemGroup_abyssgear");
            Open(LOC("Getting started"), LOC("Choose a topic to see how to start. This guide does not read your save."),
                 Screen::Guide, None, View::Search, "ItemIcon_ItemGroup_document_normal");
            if (Summary::Total(*data))
                Open(LOC("Search all"), LOC("Find records, tables and archive entries across the dataset."),
                     Screen::Results, None, View::Search, "ItemIcon_ItemGroup_document_normal");
            if (!data->records.empty())
                Open(LOC("All records"), LOC("Search names or tables. Use #123 for an exact record key."),
                     Screen::Results, None, View::Records, "ItemIcon_ItemGroup_etc_book");
            if (!data->tables.empty())
                Open(LOC("All tables"), LOC("Inspect headers, body files and readability."),
                     Screen::Results, None, View::Tables, "ItemIcon_ItemGroup_etc_book");
            if (!data->files.empty())
                Open(LOC("All archive entries"), LOC("Search paths including opaque, unsupported and encrypted files."),
                     Screen::Results, None, View::Files, "ItemIcon_ItemGroup_bag");
            if (!data->issues.empty())
            {
                char label[96];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Catalog issues"), data->issues.size());
                Open(label, LOC("Coverage may be incomplete. Inspect the reported reasons."),
                     Screen::Issues, None, View::Search, "ItemIcon_ItemGroup_special_unknown");
            }
            Refresh();
            Info(LOC("Game version"), core::GetGameVersionDisplay());
            ui::InfoRow(LOC("Files on disk"), data->manifestCount ? LOC("Manifests found") : LOC("No manifests found"),
                LOC("Files on disk do not establish ownership or activation."));
            ShowOrigin();
            Ratio(LOC("Parsed manifests"), data->manifests, data->manifestCount, LOC("Readable PAMT indexes out of those discovered."));
            Number(LOC("Archive entries"), data->files.size(), LOC("Index entries, not unique objects or owned content."));
            Number(LOC("Tables"), data->tables.size());
            Number(LOC("Header records"), data->records.size());
            Ratio(LOC("Decoded records"), summary.records[size_t(Status::Decoded)], data->records.size(), LOC("Records with verified fields, including partial decodes, out of all header records."));
            if (data->baseDiffReady)
            {
                size_t totalNew = 0;
                for (const auto& t : data->tables) totalNew += t.newCount;
                Number(LOC("New in DLC"), totalNew, LOC("Records across diffed tables whose key is absent from base 0008."));
            }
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

        void ShipsPage(Budget& budget)
        {
            ui::ListJump();
            BulkProgress();
            if (!InventoryLocked()) AdvanceTypeCache(budget);
            const uint32_t items = TableIndex("iteminfo");

            BulkRow(LOC("Unlock all ships & blueprints"), BulkKind::ShipKitAll,
                    "ItemIcon_ItemGroup_equip_ship",
                    LOC("1-click grant of Panokseon I-II, Turtle Ship I-IV essences, Ghost/Monster ship blueprints and Ship Teleporter."));
            BulkRow(LOC("Grant ship cannons, sails & upgrades"), BulkKind::ShipUpgrades,
                    "ItemIcon_ItemGroup_enchant",
                    LOC("Grants all DLC ship equipment, cannons, sails, bow/stern decors, anchors and craft recipes."));
            if (items != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Spawn ship unlock tokens"), PresetCount(ItemPreset::ShipTokens));
                Open(label, LOC("Instant-spawn Panokseon and Turtle Ship riding essence tokens (Enter: spawn)."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_key", nullptr, nullptr, nullptr,
                     {items, None, false, false, false, false, false, false, ItemPreset::ShipTokens, true});

                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Spawn ship blueprints"), PresetCount(ItemPreset::ShipBlueprints));
                Open(label, LOC("Instant-spawn Panokseon, Turtle Ship, Ghost Ship, Monster Ship blueprints & Ship Teleporter."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_craft_recipe", nullptr, nullptr, nullptr,
                     {items, None, false, false, false, false, false, false, ItemPreset::ShipBlueprints, true});

                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Spawn ride capsules & amulets"), PresetCount(ItemPreset::RideCapsules));
                Open(label, LOC("Instant-spawn Underwater Scooter Capsule, Bear/Wolf/Deer/Ibex/Warthog Amulets and WarRobot Mk IV."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_equip_horse_armor", nullptr, nullptr, nullptr,
                     {items, None, false, false, false, false, false, false, ItemPreset::RideCapsules, true});

                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Spawn ship cannons & sails"), PresetCount(ItemPreset::ShipUpgrades));
                Open(label, LOC("Instant-spawn DLC ship cannons, sails, bow/stern decors, anchors and craft recipes."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_enchant", nullptr, nullptr, nullptr,
                     {items, None, false, false, false, false, false, false, ItemPreset::ShipUpgrades, true});
            }
        }

        void VehiclesDataPage()
        {
            ui::ListJump();
            const uint32_t vehicles = TableIndex("vehicleinfo");
            const uint32_t characters = TableIndex("characterinfo");
            if (vehicles != None)
            {
                const size_t newVeh = TableNewCount("vehicleinfo");
                if (data->baseDiffReady && newVeh > 0)
                {
                    char label[128];
                    snprintf(label, sizeof(label), "%s  (%zu)", LOC("DLC-New Vehicles"), newVeh);
                    Open(label, LOC("Marine wildlife and DLC vehicles (open to spawn linked unlock capsules)."),
                         Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_vehicle_special", nullptr, nullptr, nullptr,
                         {vehicles, None, false, false, false, true});
                }
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("All Vehicles"), TableCount("vehicleinfo"));
                Open(label, LOC("All 40 vehicle definitions; open Ship, Scooter, WarMachine or Mounts to spawn unlocks."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_equip_horse_armor", nullptr, nullptr, nullptr,
                     {vehicles, None, false, false, false});
            }
            if (characters != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Crew & Stations"), CrewCount());
                Open(label, LOC("Characters with decoded ship crew stations."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_makeup_head", nullptr, nullptr, nullptr,
                     {characters, None, true, false, false});
                const size_t newChars = TableNewCount("characterinfo");
                if (data->baseDiffReady && newChars > 0)
                {
                    snprintf(label, sizeof(label), "%s  (%zu)", LOC("DLC-New Characters"), newChars);
                    Open(label, LOC("Characters newly introduced in the DLC archive."),
                         Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_makeup_head", nullptr, nullptr, nullptr,
                         {characters, None, false, false, false, true});
                }
            }
        }

        void ShipTokensPage(Budget& budget)
        {
            ui::ListJump();
            const uint32_t items = TableIndex("iteminfo");
            if (items == None || TokenCount() == 0)
            {
                ui::InfoRow(LOC("Ship unlock tokens"), LOC("No indexed data"));
                return;
            }
            auto& l = shipTokens.list;
            l.view = View::Definition;
            l.tableFilter = items;
            l.tokenOnly = true;
            l.spawnMode = true;
            List(shipTokens, budget);
        }

        void PacksPage(Budget& budget)
        {
            ui::ListJump();
            BulkProgress();
            if (!InventoryLocked()) AdvanceTypeCache(budget);
            const uint32_t ent = TableIndex("entitlementinfo");
            const uint32_t items = TableIndex("iteminfo");

            BulkRow(LOC("Claim all DLC & edition bonus packs"), BulkKind::AllEntitlementRewards,
                    "ItemIcon_ItemGroup_etc_quest_equip_special_boss",
                    LOC("1-click grant of EVERY item across all 37 DLC, Pre-Order, Deluxe, Ultimate, Twitch and BiliBili packs."));
            if (ent != None)
            {
                const size_t newEnt = TableNewCount("entitlementinfo");
                if (data->baseDiffReady && newEnt > 0)
                {
                    char label[128];
                    snprintf(label, sizeof(label), "%s  (%zu)", LOC("DLC01 Bonus & Twitch Drops"), newEnt);
                    Open(label, LOC("Open any DLC01 bonus or Twitch Drop pack to claim all of its items in 1 click."),
                         Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_quest_equip_special_boss", nullptr, nullptr, nullptr,
                         {ent, None, false, false, false, true});
                }
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("All Edition & Drops Packs"), TableCount("entitlementinfo"));
                Open(label, LOC("All 37 packs (Ultimate PS5/Xbox/Steam, Deluxe, Pre-Order, Exclusive, Twitch, BiliBili) - open to claim."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_quest_equip_special_boss", nullptr, nullptr, nullptr,
                     {ent, None, false, false, false});
            }
            if (items != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Spawn permanent unlock tokens"), PresetCount(ItemPreset::PermanentTokens));
                Open(label, LOC("Instant-spawn Inventory Expansions 1-4, Pet Slot Expansions, Bank/Furniture Permits & Licenses."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_key", nullptr, nullptr, nullptr,
                     {items, None, false, false, false, false, false, false, ItemPreset::PermanentTokens, true});

                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Spawn boss & camp rewards"), PresetCount(ItemPreset::BossAndCampRewards));
                Open(label, LOC("Instant-spawn Breath Stat Elixir and Camp Management rewards (Sawmill, Pub, Forge, Clothier)."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_potion", nullptr, nullptr, nullptr,
                     {items, None, false, false, false, false, false, false, ItemPreset::BossAndCampRewards, true});
            }
        }

        void GroupRows(const std::vector<uint32_t>& groups, const char* desc, bool spawnMode = false)
        {
            const uint32_t items = TableIndex("iteminfo");
            for (uint32_t id : groups)
            {
                if (id >= data->records.size()) continue;
                const auto& group = data->records[id];
                auto& text = labelScratch;
                browse::CategoryLabel(text, group.name, "iteminfo");
                if (text.empty()) continue;
                char label[192];
                snprintf(label, sizeof(label), "%s  (%zu)", text.c_str(), MemberCount(group));
                Open(label, desc, Screen::Results, None, View::Definition,
                     GroupCategoryIcon(group.name), text.c_str(), nullptr, nullptr,
                     {items, id, false, false, false, false, false, false, ItemPreset::None, spawnMode});
            }
        }

        void ItemGroupsPage()
        {
            ui::ListJump();
            BuildGroups();
            if (categoryGroups.empty())
            {
                ui::InfoRow(LOC("Native Item Categories"), LOC("No indexed data"));
                return;
            }
            GroupRows(categoryGroups, LOC("Instant-spawn items from this native category."), true);
        }

        void ItemsPage()
        {
            ui::ListJump();
            BuildGroups();
            const uint32_t items = TableIndex("iteminfo");
            if (items == None)
            {
                ui::InfoRow(LOC("Spawn DLC Items"), LOC("No indexed data"));
                return;
            }
            const size_t newItems = TableNewCount("iteminfo");
            if (data->baseDiffReady && newItems > 0)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Spawn DLC-New Items"), newItems);
                Open(label, LOC("Instant-spawn any of the newly added DLC items (Enter: spawn, Left/Right: qty)."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_bag", nullptr, nullptr, nullptr,
                     {items, None, false, false, false, true, false, false, ItemPreset::None, true});
            }
            auto openPreset = [&](const char* locKey, ItemPreset preset, const char* icon, const char* desc) {
                const size_t cnt = PresetCount(preset);
                if (!cnt) return;
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC(locKey), cnt);
                Open(label, LOC(desc), Screen::Results, None, View::Definition, icon, nullptr, nullptr, nullptr,
                     {items, None, false, false, false, false, false, false, preset, true});
            };
            openPreset("Weapons & Shields (DLC)", ItemPreset::DlcWeapons,
                       "ItemIcon_ItemGroup_weapon",
                       "Instant-spawn DLC-new swords, spears, hammers, cannons, speargun and shields.");
            openPreset("Armor, Diving & Jetpacks (DLC)", ItemPreset::DlcArmorAndPacks,
                       "ItemIcon_ItemGroup_armor",
                       "Instant-spawn Diving Suits, Propulsion/Rocket/MachineGun Backpacks, DLC outfits and pet armor.");
            openPreset("Ship Parts, Cannons & Sails", ItemPreset::ShipUpgrades,
                       "ItemIcon_ItemGroup_equip_ship",
                       "Instant-spawn DLC ship cannons, sails, anchors, bow/stern decors and craft recipes.");
            openPreset("Abyss Gear, Artifacts & Maps", ItemPreset::AbyssAndTreasures,
                       "ItemIcon_ItemGroup_abyssgear",
                       "Instant-spawn DLC Abyss Gear skills, Sealed Ocean Artifacts, 40 Ocean Treasure Maps and Breath Elixir.");
            openPreset("Food, Elixirs & Recipes (DLC)", ItemPreset::DlcConsumables,
                       "ItemIcon_ItemGroup_dish",
                       "Instant-spawn DLC seafood dishes, breath elixirs, potions and crafting recipes.");
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Spawn All Archive Items"), TableCount("iteminfo"));
                Open(label, LOC("Instant-spawn any item from the full DLC archive."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_goods", nullptr, nullptr, nullptr,
                     {items, None, false, false, false, false, false, false, ItemPreset::None, true});
            }
            if (!categoryGroups.empty())
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Native Item Categories"), categoryGroups.size());
                ui::SubmenuItem(label, "ItemIcon_ItemGroup_etc_book", "dlc_item_groups",
                                LOC("Browse every native item group from the DLC archive to spawn its items."));
            }
        }

        void HousesPage(Budget& budget)
        {
            ui::ListJump();
            BulkProgress();
            if (!InventoryLocked()) AdvanceTypeCache(budget);
            BuildGroups();
            const uint32_t items = TableIndex("iteminfo");

            BulkRow(LOC("Grant housing & camp builder kit"), BulkKind::HousingKit,
                    "ItemIcon_ItemGroup_collection",
                    LOC("1-click grant of Housing Construction Recipe Books, camp management rewards and furniture permits."));
            if (items != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Spawn housing recipe books"), PresetCount(ItemPreset::HousingBooks));
                Open(label, LOC("Instant-spawn Housing Construction Recipe Books (doors, windows, roofs, stairs, finishes)."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_book_recipe", nullptr, nullptr, nullptr,
                     {items, None, false, false, false, false, false, false, ItemPreset::HousingBooks, true});

                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Spawn housing & furniture items"), PresetCount(ItemPreset::HousingItems));
                Open(label, LOC("Instant-spawn DLC-new furniture, housing crafting stations and camp decor items."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_equip_tool", nullptr, nullptr, nullptr,
                     {items, None, false, false, false, false, false, false, ItemPreset::HousingItems, true});
            }
            if (!houseGroups.empty())
                GroupRows(houseGroups, LOC("Instant-spawn DLC housing & camp items."), true);
        }

        void HousesDataPage()
        {
            ui::ListJump();
            const uint32_t houses = TableIndex("houseinfo");
            const uint32_t objects = TableIndex("housingobjectinfo");
            const uint32_t objGroups = TableIndex("housingobjectgroupinfo");
            const uint32_t gv = TableIndex("gameplayvariableinfo");
            if (houses != None)
            {
                char label[128];
                const size_t newH = TableNewCount("houseinfo");
                if (data->baseDiffReady && newH > 0)
                    snprintf(label, sizeof(label), "%s  (%zu / %zu %s)", LOC("Houses"), TableCount("houseinfo"), newH, LOC("new"));
                else
                    snprintf(label, sizeof(label), "%s  (%zu)", LOC("Houses"), TableCount("houseinfo"));
                Open(label, LOC("Decoded player houses, castles and management facilities with region phases."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_collection", nullptr, nullptr, nullptr,
                     {houses, None, false, false, false});
            }
            if (objGroups != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Furniture Groups"), TableCount("housingobjectgroupinfo"));
                Open(label, LOC("Housing furniture collections linking directly to their placeable objects."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_equip_tool", nullptr, nullptr, nullptr,
                     {objGroups, None, false, false, false});
            }
            if (objects != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Housing Objects"), TableCount("housingobjectinfo"));
                Open(label, LOC("Placeable DLC furniture and camp decor definitions with gimmick and group links."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_collection", nullptr, nullptr, nullptr,
                     {objects, None, false, false, false});
            }
            if (gv != None)
            {
                Open(LOC("Camp & House Flags"), LOC("Decoded BaseCamp and House_Construction gameplay variable definitions."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_key", nullptr, nullptr, nullptr,
                     {gv, None, false, false, false, false, true, false});
            }
        }

        void RegionsPage()
        {
            ui::ListJump();
            const uint32_t regions = TableIndex("regioninfo");
            const uint32_t gimmicks = TableIndex("gimmickinfo");
            const uint32_t nodes = TableIndex("factionnode");
            if (regions == None && gimmicks == None && nodes == None)
            {
                ui::InfoRow(LOC("Regions & Sea"), LOC("No indexed data"));
                return;
            }
            if (regions != None)
            {
                const size_t newReg = TableNewCount("regioninfo");
                if (data->baseDiffReady && newReg > 0)
                {
                    char label[128];
                    snprintf(label, sizeof(label), "%s  (%zu)", LOC("DLC-New Sea & Islands"), newReg);
                    Open(label, LOC("Sea zones and islands newly introduced in the DLC archive."),
                         Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_treasuremap", nullptr, nullptr, nullptr,
                         {regions, None, false, false, false, true});
                }
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("All regions"), TableCount("regioninfo"));
                Open(label, LOC("All regions, location names, shipyards, gimmicks and spawn paths."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_treasuremap", nullptr, nullptr, nullptr,
                     {regions, None, false, false, false});
            }
            if (gimmicks != None)
            {
                Open(LOC("Shipyards & Sea Gimmicks"), LOC("Ship, boat, shipyard, air-pocket and ocean gimmick records indexed from DLC."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_lure", nullptr, nullptr, nullptr,
                     {gimmicks, None, false, false, false, false, false, true});
            }
            if (nodes != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Faction Nodes"), TableCount("factionnode"));
                Open(label, LOC("Faction strongholds, camps and island nodes indexed from DLC."),
                     Screen::Results, None, View::Definition, "cd_icon_map_node_tooltip_protection_00", nullptr, nullptr, nullptr,
                     {nodes, None, false, false, false});
            }
        }

        void QuestsPage()
        {
            ui::ListJump();
            const uint32_t groups = TableIndex("questgroupinfo");
            const uint32_t quests = TableIndex("questinfo");
            const uint32_t gauges = TableIndex("questgaugeinfo");
            const uint32_t achievements = TableIndex("platformachievementinfo");
            if (quests != None && data->baseDiffReady && TableNewCount("questinfo") > 0)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("DLC-New Quests"), TableNewCount("questinfo"));
                Open(label, LOC("Quests newly introduced in the DLC archive."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_quest_memory", nullptr, nullptr, nullptr,
                     {quests, None, false, false, false, true});
            }
            if (groups != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Quest Groups"), TableCount("questgroupinfo"));
                Open(label, LOC("Quest definitions and links, not saved progress."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_quest_memory", nullptr, nullptr, nullptr,
                     {groups, None, false, false, false});
            }
            if (quests != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("All Quests"), TableCount("questinfo"));
                Open(label, LOC("Quest definitions and links, not saved progress."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_etc_quest_memory", nullptr, nullptr, nullptr,
                     {quests, None, false, false, false});
            }
            if (gauges != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("Gauges"), TableCount("questgaugeinfo"));
                Open(label, LOC("Quest gauge definitions and progress rules."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_artifact", nullptr, nullptr, nullptr,
                     {gauges, None, false, false, false});
            }
            if (achievements != None)
            {
                char label[128];
                snprintf(label, sizeof(label), "%s  (%zu)", LOC("DLC Achievements"), TableCount("platformachievementinfo"));
                Open(label, LOC("Platform achievements decoded with their linked quests."),
                     Screen::Results, None, View::Definition, "ItemIcon_ItemGroup_equip_contributionitem", nullptr, nullptr, nullptr,
                     {achievements, None, false, false, false});
            }
            if (groups == None && quests == None && gauges == None && achievements == None)
                ui::InfoRow(LOC("Quests & Gauges"), LOC("No indexed data"));
        }

        void Home()
        {
            ui::SubmenuItem(LOC("Ocean & Ship Cheats"), "ItemIcon_ItemGroup_abyssgear", "dlc_live_cheats",
                            LOC("Real-time gameplay cheats: Infinite Breath, Super Swim Speed, Unsinkable Ship God Mode & Ship Speed Boost."));
            ui::SubmenuItem(LOC("Quick Kits & 1-Click Unlocks"), "ItemIcon_ItemGroup_etc_key", "dlc_cheats",
                            LOC("1-click DLC kits: Ships, Diving Suit, Weapons, Jetpacks, Housing, Bonus Packs & Bulk Grants."));
            ui::SubmenuItem(LOC("Spawn DLC Items"), "ItemIcon_ItemGroup_bag", "dlc_items",
                            LOC("Instant DLC item spawner with real item artwork, live names and quantity controls."));
            ui::SubmenuItem(LOC("Ships, Mounts & Cannons"), "ItemIcon_ItemGroup_equip_ship", "dlc_ships",
                            LOC("Unlock Panokseon/Turtle/Ghost ships, spawn underwater scooter, ride amulets, cannons & sails."));
            ui::SubmenuItem(LOC("Reward Packs & Unlocks"), "ItemIcon_ItemGroup_etc_quest_equip_special_boss", "dlc_packs",
                            LOC("Claim all 37 DLC/Ultimate/Deluxe/Pre-Order/Twitch/BiliBili reward packs & permanent tokens."));
            ui::SubmenuItem(LOC("Housing & Camp Spawner"), "ItemIcon_ItemGroup_collection", "dlc_houses",
                            LOC("1-click builder kit, spawn 77 housing recipe books and 187 DLC furniture & camp decor items."));
            ui::SubmenuItem(LOC("Archive Database (Read-Only)"), "ItemIcon_ItemGroup_etc_book", "dlc_catalog",
                            LOC("Read-only archive inspector: raw Quests, Regions, Vehicles, Houses, Gameplay Variables & diagnostics."));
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
            if (data && summary.Ready(*data) && loggedGeneration != generation)
            {
                loggedGeneration = generation;
                size_t totalNew = 0;
                for (const auto& t : data->tables) totalNew += t.newCount;
                if (data->issues.empty())
                {
                    LOG_OK("dlc: catalog ready - packages=%zu manifests=%u/%u tables=%zu records=%zu (decoded=%zu new=%zu) baseDiff=%d",
                           data->packages.size(), data->manifests, data->manifestCount,
                           data->tables.size(), data->records.size(),
                           summary.records[size_t(Status::Decoded)], totalNew,
                           data->baseDiffReady ? 1 : 0);
                }
                else
                {
                    LOG_WARN("dlc: catalog ready with %zu issue(s) (first: %s) - manifests=%u/%u records=%zu",
                             data->issues.size(), data->issues.front().c_str(),
                             data->manifests, data->manifestCount, data->records.size());
                }
            }
            while (!trail.empty() && cur != trail.back().id) trail.pop_back();
            ui::Begin(trail.empty() ? nullptr : trail.back().title);
            if (!data)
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
            else if (cur.empty()) { ui::ListJump(); Home(); }
            else if (cur == "dlc_live_cheats") LiveCheatsPage();
            else if (cur == "dlc_ships") ShipsPage(budget);
            else if (cur == "dlc_data_vehicles") VehiclesDataPage();
            else if (cur == "dlc_ship_tokens") ShipTokensPage(budget);
            else if (cur == "dlc_packs") PacksPage(budget);
            else if (cur == "dlc_houses") HousesPage(budget);
            else if (cur == "dlc_data_houses") HousesDataPage();
            else if (cur == "dlc_items") ItemsPage();
            else if (cur == "dlc_item_groups") ItemGroupsPage();
            else if (cur == "dlc_regions") RegionsPage();
            else if (cur == "dlc_quests") QuestsPage();
            else if (cur == "dlc_cheats") CheatsPage(budget);
            else if (cur == "dlc_catalog") CatalogPage();
            else if (trail.empty()) ui::InfoRow(LOC("Selection expired"), LOC("Go back"), LOC("The catalog changed. Return to the list and select a new entry."));
            else
            {
                auto& p = trail.back();
                switch (p.screen)
                {
                case Screen::Results: List(p, budget); break;
                case Screen::Record: Definition(p, budget); break;
                case Screen::Technical: Technical(p); break;
                case Screen::File: FilePage(data->files[p.owner]); break;
                case Screen::Table: TablePage(data->tables[p.owner], p.owner); break;
                case Screen::Issues: Issues(p); break;
                case Screen::Guide: ExpansionGuide(); break;
                case Screen::Mechanics: Mechanics(); break;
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
