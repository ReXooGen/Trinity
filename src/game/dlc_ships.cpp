#include "dlc_ships.h"

#include <charconv>
#include <cmath>
#include <cstring>
#include <utility>

namespace trinity::game::dlc
{
    namespace
    {
        // Unaligned little-endian archive values, not resolved resident indices.
        template<class T> T load(const uint8_t* p)
        {
            T value;
            std::memcpy(&value, p, sizeof(value));
            return value;
        }

        struct Row
        {
            const uint8_t* p;
            size_t left;

            bool skip(size_t bytes)
            {
                if (bytes > left) return false;
                p += bytes;
                left -= bytes;
                return true;
            }

            bool marker(uint8_t expected)
            {
                return left && *p == expected && skip(1);
            }

            bool list(size_t stride)
            {
                if (left < 4) return false;
                const auto n = load<uint32_t>(p);
                return skip(4) && n <= left / stride && skip(n * stride);
            }

            bool token(std::string_view& out)
            {
                const auto* start = p;
                if (!list(1)) return false;
                const auto n = load<uint32_t>(start);
                if (n > 255) return false;
                out = {reinterpret_cast<const char*>(start + 4), n};
                for (char ch : out) if (ch < ' ' || ch > '~') return false;
                return true;
            }
        };

        void number(Detail& d, std::string label, uint64_t value)
        {
            d.fields.push_back({std::move(label), std::to_string(value)});
        }

        // Repeated unconfigured StringInfo key on this archive, not a resident FFFF.
        constexpr uint32_t BlankString = 0xEAC5E173u;

        unsigned configurations(Detail& d, const uint8_t* pairs, unsigned capacity, const char* label)
        {
            unsigned count = 0;
            for (unsigned i = 0; i < capacity; ++i, pairs += 8)
            {
                const auto a = load<uint32_t>(pairs);
                const auto b = load<uint32_t>(pairs + 4);
                if (a == BlankString && b == BlankString) continue;
                ++count;
                const auto slot = label + std::to_string(i);
                if (a != BlankString) d.refs.push_back({slot + " A", "stringinfo", a, None, {}});
                if (b != BlankString) d.refs.push_back({slot + " B", "stringinfo", b, None, {}});
            }
            return count;
        }

        bool vehicle(const uint8_t* b, size_t size, Record& record)
        {
            if (size < 216 || load<uint16_t>(b) != record.key || b[6] > 1 || b[8] > 1 ||
                b[9] > 1 || b[15] > 2 || b[16] > 16) return false;

            Row row{b + 56, size - 56};
            std::string_view tag;
            if (!row.token(tag) || !row.skip(8)) return false; // height, vehicleTypeNameHash
            const auto* seats = row.p;
            if (!row.skip((16 + 2) * 8 + 4)) return false;
            const auto cargo = load<uint32_t>(row.p - 4);
            if (cargo != row.left || cargo > 16) return false;
            for (size_t i = 0; i < cargo; ++i) if (row.p[i] >= 16) return false;

            Detail d;
            const auto map = load<uint32_t>(b + 24);
            d.fields.reserve(10 + !tag.empty() + cargo);
            d.refs.reserve(b[15] + b[16] + (map != 0));
            number(d, "Static index", load<uint32_t>(b + 2));
            number(d, "Blocked", b[6]);
            number(d, "Platform vehicle", b[9]);
            number(d, "Send damage to (raw)", b[10]);
            number(d, "Vehicle type hash", load<uint32_t>(seats - 4));
            if (!tag.empty()) d.fields.push_back({"Docking tag", std::string(tag)});
            number(d, "Max seats", b[16]);
            number(d, "Seat configs", configurations(d, seats, 16, "Seat "));
            number(d, "Max attachments", b[15]);
            number(d, "Attachment configs", configurations(d, seats + 16 * 8, 2, "Attachment "));
            number(d, "Cargo seats", cargo);
            for (size_t i = 0; i < cargo; ++i) number(d, "Cargo seat index", row.p[i]);
            if (map) d.refs.push_back({"Map texture", "uimaptextureinfo", map, None, {}});
            record.detail = std::move(d);
            if (record.reason.empty()) record.reason = "Partial: vehicle layout and references";
            return true;
        }

        // Walk the observed CharacterInfo variant in serializer order. Unsupported
        // optional payloads stop here; never scan for a plausible station prefix.
        bool toStations(Row& r)
        {
            if (!r.skip(290) || !r.marker(2) || !r.skip(40)) return false; // vision branch
            for (int i = 0; i < 2; ++i) if (!r.skip(9) || !r.list(1)) return false; // localized name, description
            if (!r.list(1) || !r.skip(40) || !r.marker(0) || !r.skip(24)) return false; // edit name, timers, camp, catch, children
            if (!r.marker(1) || !r.skip(9) || !r.list(1) || !r.marker(0) || !r.marker(0)) return false;

            // Origin and mercenary flags include a counted alive-skill list.
            if (!r.skip(6) || !r.list(8) || !r.skip(20) || !r.marker(1) ||
                !r.skip(6) || !r.list(8) || !r.skip(20)) return false;
            for (int i = 0; i < 4; ++i) if (!r.marker(1) || !r.list(8)) return false;
            if (!r.list(4) || !r.list(4) || !r.list(4) || !r.marker(0)) return false; // interactions, share, inspect
            if (!r.list(2) || !r.list(2) || !r.skip(4)) return false; // groups, regions, type
            if (!r.marker(0) || !r.marker(0) || !r.marker(0) || !r.list(12) || !r.marker(0)) return false;
            if (!r.list(64) || !r.marker(0) || !r.marker(1) || !r.list(20) || !r.marker(0)) return false; // equipment, seeds, prices
            if (!r.marker(1) || !r.list(4) || !r.marker(1) || r.left < 4) return false; // inventory, docking children
            const auto children = load<uint32_t>(r.p);
            if (!r.skip(4) || children > r.left / 88) return false;
            for (uint32_t i = 0; i < children; ++i)
            {
                // Four length-prefixed tokens; both docking hash arrays have four elements.
                if (!r.skip(12) || !r.list(1) || !r.list(1) || !r.skip(42) ||
                    !r.list(1) || !r.skip(17) || !r.list(1) || !r.skip(1)) return false;
            }
            // Empty optionals and lists from docking events through buff overlay map.
            if (r.left < 35) return false;
            for (int i = 0; i < 35; ++i) if (r.p[i]) return false;
            return r.skip(35) && r.marker(1);
        }

        bool stationTail(Row& r)
        {
            // No management buff; four usage bytes, stat flag, group, difficulty.
            if (!r.marker(0) || !r.skip(4) || !r.marker(0) || !r.skip(8)) return false;
            for (int i = 0; i < 2; ++i) if (!r.marker(1) || !r.skip(5 * 12)) return false;
            if (r.left < 4) return false;
            const auto levels = load<uint32_t>(r.p);
            if (!r.skip(4) || levels > r.left / 58) return false;
            for (uint32_t i = 0; i < levels; ++i)
            {
                if (!r.skip(36) || !r.list(4) || !r.list(4) || !r.list(24) ||
                    !r.list(40) || !r.list(1) || !r.skip(2)) return false;
            }
            return r.list(4) && r.marker(0) && r.list(8) && !r.left;
        }

        struct Station
        {
            std::string_view socket;
            uint32_t key, members, skill, knowledge, icon, background, check;
            uint8_t isDefault, spawn, required;

            bool read(Row& r)
            {
                if (!r.skip(4)) return false;
                key = load<uint32_t>(r.p - 4);
                if (!key || !r.token(socket) || !r.skip(35)) return false;
                const auto* p = r.p - 35;
                members = load<uint32_t>(p);
                skill = load<uint32_t>(p + 4);
                if (!std::isfinite(load<float>(p + 8)) || !std::isfinite(load<float>(p + 12))) return false;
                knowledge = load<uint32_t>(p + 16);
                icon = load<uint32_t>(p + 20);
                background = load<uint32_t>(p + 24);
                check = load<uint32_t>(p + 28);
                isDefault = p[32];
                spawn = p[33];
                required = p[34];
                return isDefault <= 1 && spawn <= 1 && required <= 1;
            }

            void publish(Detail& d, unsigned ordinal) const
            {
                const auto label = "Station " + std::to_string(ordinal);
                number(d, label + " key", key);
                d.fields.push_back({label + " socket", std::string(socket)});
                number(d, label + " members", members);
                d.fields.push_back({label + " flags", "Default=" + std::to_string(isDefault) +
                    " Spawn=" + std::to_string(spawn) + " Required=" + std::to_string(required)});
                if (skill) d.refs.push_back({label + " skill", "skill", skill, None, {}});
                if (knowledge) d.refs.push_back({label + " knowledge", "knowledgeinfo", knowledge, None, {}});
                if (icon != BlankString) d.refs.push_back({label + " icon", "stringinfo", icon, None, {}});
                if (background != BlankString) d.refs.push_back({label + " background", "stringinfo", background, None, {}});
                if (check != BlankString) d.refs.push_back({label + " check icon", "stringinfo", check, None, {}});
            }
        };

        bool stations(Row r, Detail& d, uint16_t vehicleKey)
        {
            if (!toStations(r) || !r.skip(4)) return false;
            const auto count = load<uint32_t>(r.p - 4);
            constexpr unsigned Limit = 32; // decoder bound, not a game limit
            if (!count || count > Limit || count > r.left / 43) return false;
            Station entries[Limit];
            uint64_t members = 0;
            for (unsigned i = 0; i < count; ++i)
            {
                if (!entries[i].read(r)) return false;
                members += entries[i].members;
            }
            if (!stationTail(r)) return false;
            d.category = "Ship stations";
            d.fields.reserve(2 + count * 4);
            d.refs.reserve(1 + count * 5);
            d.refs.push_back({"Vehicle", "vehicleinfo", vehicleKey, None, {}});
            number(d, "Stations", count);
            number(d, "Members", members);
            for (unsigned i = 0; i < count; ++i) entries[i].publish(d, i + 1);
            return true;
        }
        bool readLocalizedToken(const uint8_t* b, size_t size, size_t& pos, uint64_t& tokenOut)
        {
            tokenOut = 0;
            if (pos + 13 > size) return false;
            const uint8_t kind = b[pos];
            const uint64_t tok = load<uint64_t>(b + pos + 1);
            const uint32_t len = load<uint32_t>(b + pos + 9);
            if (len > 24 || pos + 13 + len > size) return false;
            if (!tok)
            {
                if (kind != 0 || len != 0) return false;
                pos += 13;
                return true;
            }
            if (!len) return false;
            const char* begin = reinterpret_cast<const char*>(b + pos + 13);
            uint64_t parsed = 0;
            const auto res = std::from_chars(begin, begin + len, parsed);
            if (res.ec != std::errc{} || res.ptr != begin + len || parsed != tok) return false;
            tokenOut = tok;
            pos += 13 + len;
            return true;
        }
    }

    bool DecodeShip(std::string_view table, const uint8_t* bytes, size_t size, Record& record)
    {
        if (!bytes || size != record.bodySize) return false;
        if (table == "vehicleinfo") return vehicle(bytes, size, record);
        if (table != "characterinfo" || size < 331 || load<uint32_t>(bytes) != record.key || bytes[8] > 1)
            return false;

        // _vehicleInfo is a serialized u16 at +221. It is independent of the
        // later station list; a missing/unsupported suffix cannot imply zero crew.
        const auto key = load<uint16_t>(bytes + 221);
        const auto staticIdx = load<uint32_t>(bytes + 4);
        const uint8_t blocked = bytes[8];
        Detail d;
        const bool crew = key != 0 && stations({bytes, size}, d, key);
        if (key && !crew) d.refs.push_back({"Vehicle", "vehicleinfo", key, None, {}});

        // Verified vision-branch offsets across all 7,595 PE4014 CharacterInfo rows:
        //   marker @ +290 == 2 -> localized name/description at +331
        //   marker @ +290 == 0 -> localized name/description at +335
        uint64_t nameToken = 0, descToken = 0;
        const uint8_t visionMode = bytes[290];
        size_t locPos = visionMode == 2 ? 331 : (visionMode == 0 ? 335 : size);
        const bool hasLoc = locPos < size &&
                            readLocalizedToken(bytes, size, locPos, nameToken) &&
                            readLocalizedToken(bytes, size, locPos, descToken);

        if (!key && !hasLoc) return false;

        number(d, "Static index", staticIdx);
        d.fields.push_back({"Blocked", blocked ? "Yes" : "No"});
        if (hasLoc)
        {
            if (nameToken) number(d, "Name token", nameToken);
            if (descToken) number(d, "Description token", descToken);
        }
        if (d.category.empty()) d.category = key ? "Vehicle character" : "Character";

        record.detail = std::move(d);
        if (record.reason.empty())
            record.reason = crew ? "Partial: vehicle and station data"
                          : key  ? "Partial: character metadata and vehicle reference"
                                 : "Partial: character identity metadata";
        return true;
    }
}
