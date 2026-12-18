#include "dlc_catalog.h"
#include "dlc_browse.h"
#include "dlc_extra.h"
#include "dlc_items.h"
#include "dlc_quests.h"
#include "dlc_ships.h"
#include "pak_index.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace trinity::game::dlc
{
namespace
{
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;
using Decoder = decltype(&DecodeItem);
constexpr uint32_t MaxRows = 500000, MaxFiles = 1000000, MaxTables = 4096;
constexpr uint32_t MaxHeader = 4u << 20, MaxBody = 48u << 20;
constexpr std::string_view Bin = "gamedata/binarystaticinfo__/bin";

constexpr bool supportedBodyRevision(uint16_t rev)
{
    return rev == 4014 || rev == 4090;
}

Decoder decoder(std::string_view name)
{
    if (name == "iteminfo" || name == "itemgroupinfo" || name == "itemuseinfo" || name == "stringinfo") return DecodeItem;
    if (name == "characterinfo" || name == "vehicleinfo") return DecodeShip;
    if (name == "regioninfo" || name == "questinfo" || name == "questgroupinfo" || name == "questgaugeinfo") return DecodeQuest;
    if (name == "houseinfo" || name == "housingobjectinfo" || name == "housingobjectgroupinfo" ||
        name == "gameplayvariableinfo" || name == "entitlementinfo" || name == "dropsetinfo" ||
        name == "platformachievementinfo") return DecodeExtra;
    return nullptr;
}

std::string_view tableAlias(std::string_view name)
{
    if (name == "factioninfo") return "faction";
    if (name == "factionnodeinfo") return "factionnode";
    return name;
}

bool isDlcPackageName(std::string_view name)
{
    if (name.size() < 5) return false;
    auto lo = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c; };
    if (lo(name[0]) != 'd' || lo(name[1]) != 'l' || lo(name[2]) != 'c' || name[3] != '_') return false;
    for (size_t i = 4; i < name.size(); ++i)
    {
        const char c = name[i];
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        if (!ok) return false;
    }
    return true;
}

bool readMetaStringAt(const fs::path& file, size_t lenOffset, std::string& out)
{
    out.clear();
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    const auto endPos = in.tellg();
    if (endPos < 0 || size_t(endPos) < lenOffset + 4 || size_t(endPos) > 4096) return false;
    in.seekg(std::streamoff(lenOffset), std::ios::beg);
    uint8_t hdr[4]{};
    if (!in.read(reinterpret_cast<char*>(hdr), 4)) return false;
    const uint32_t len = uint32_t(hdr[0]) | (uint32_t(hdr[1]) << 8) | (uint32_t(hdr[2]) << 16) | (uint32_t(hdr[3]) << 24);
    if (!len || len > 128 || lenOffset + 4 + len > size_t(endPos)) return false;
    std::string s(len, '\0');
    if (!in.read(s.data(), len)) return false;
    for (char c : s) if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7E) return false;
    out = std::move(s);
    return true;
}

uint32_t word(const uint8_t* p, unsigned width = 4)
{
    const uint32_t low = p[0] | (uint32_t(p[1]) << 8);
    return width == 2 ? low : low | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool safePath(std::string_view s)
{
    if (s.empty() || s.size() > 2048 || s.find_first_of("\\:") != s.npos) return false;
    for (;;)
    {
        const auto end = s.find('/');
        const auto part = s.substr(0, end);
        if (part.empty() || part == "." || part == "..") return false;
        if (end == s.npos) return true;
        s.remove_prefix(end + 1);
    }
}

struct Stamp
{
    uintmax_t size = 0;
    fs::file_time_type time{};
    bool valid = false;
    explicit Stamp(const fs::path& path, bool directory = false)
    {
        std::error_code ec;
        const auto status = fs::symlink_status(path, ec);
        if (ec || !(directory ? fs::is_directory(status) : fs::is_regular_file(status))) return;
        if (!directory) size = fs::file_size(path, ec);
        if (ec) return;
        time = fs::last_write_time(path, ec);
        valid = !ec;
    }
    bool operator==(const Stamp& other) const
    {
        return valid == other.valid && (!valid || (size == other.size && time == other.time));
    }
};

struct Source
{
    fs::path path;
    bool directory;
    Stamp stamp;
    explicit Source(const fs::path& p, bool dir = false) : path(p), directory(dir), stamp(p, dir) {}
    bool unchanged() const { return stamp == Stamp(path, directory); }
};

struct Chunk
{
    uint32_t number, source;
    uint16_t packageIdx = 0;
    pak::ArchiveIndex index;
};

struct Row
{
    uint64_t key;
    uint32_t header, offset, size;
    std::string_view name;
};

// Try all count/key width combinations, one row at a time. Do not commit even
// the first record until the entire header has exactly one valid reading.
struct Header
{
    Bytes bytes;
    std::vector<Row> rows, candidate;
    unsigned trial = 0, successes = 0, keyWidth = 0, acceptedKeyWidth = 0;
    uint32_t count = 0, pos = 0;

    bool next(uint32_t bodySize)
    {
        if (trial >= 6) return false;
        if (!pos)
        {
            pos = trial < 3 ? 2 : 4;
            keyWidth = 2u << (trial % 3);
            if (pos > bytes.size()) { reject(); return true; }
            count = word(bytes.data(), pos);
            if (!count || count > MaxRows || count > (bytes.size() - pos) / (keyWidth + 12))
            { reject(); return true; }
            candidate.reserve(count);
        }
        const auto* p = bytes.data();
        if (bytes.size() - pos < keyWidth + 12) { reject(); return true; }
        Row row{};
        row.header = pos;
        row.key = word(p + pos, keyWidth == 2 ? 2 : 4);
        if (keyWidth == 8) row.key |= uint64_t(word(p + pos + 4)) << 32;
        pos += keyWidth;
        const auto length = word(p + pos);
        pos += 4;
        if (length > 4096 || length > bytes.size() - pos - 8) { reject(); return true; }
        row.name = {reinterpret_cast<const char*>(p + pos), length};
        if (row.name.find('\0') != row.name.npos || !pak::ValidNameUtf8(row.name)) { reject(); return true; }
        pos += length;
        row.offset = word(p + pos);
        row.size = word(p + pos + 4);
        pos += 8;
        if (row.offset > bodySize || row.size > bodySize - row.offset) { reject(); return true; }
        candidate.push_back(row);
        if (candidate.size() == count)
        {
            if (pos == bytes.size())
            {
                ++successes;
                acceptedKeyWidth = keyWidth;
                rows.swap(candidate);
            }
            reject();
        }
        return true;
    }

    void reject() { candidate.clear(); pos = 0; ++trial; }
    bool empty() const
    {
        return (bytes.size() == 2 || bytes.size() == 4) && word(bytes.data(), unsigned(bytes.size())) == 0;
    }
};

struct Plan
{
    uint32_t chunk = 0;
    bool duplicate = false;
    Header header;
};

struct BaseTable
{
    std::string_view name;
    bool keepLabels = false;
    File header, body;
    bool found = false, paired = false, duplicate = false, parsed = false;
    std::unordered_map<uint64_t, std::string> labels;
    std::unordered_set<uint64_t> keySet;
    BaseTable(std::string_view n, bool labelsOn) : name(n), keepLabels(labelsOn) {}
};

using KeyMap = std::unordered_map<uint64_t, uint32_t>;
struct Keys
{
    size_t count = 0;
    KeyMap ids;
};

File metadata(uint32_t chunk, uint16_t packageIdx, const pak::IndexFile& f)
{
    File file;
    file.chunk = chunk; file.packageIdx = packageIdx; file.paz = f.paz; file.indexOffset = f.indexOffset;
    file.offset = f.offset; file.stored = f.stored; file.size = f.size; file.comp = f.comp;
    if (f.comp & 0x30) { file.status = Status::Encrypted; file.reason = "Encrypted"; }
    else if (f.comp != 0 && f.comp != 2) { file.status = Status::Unsupported; file.reason = "Method not read"; }
    else if (!f.comp && f.stored != f.size) { file.status = Status::Unsupported; file.reason = "Stored size mismatch"; }
    return file;
}
}

struct Loader::State
{
    enum class Phase { Retire, Open, Discover, Manifests, Files, Headers, Rows, Base, Resolve, Items, Icons, Verify, Done };
    std::unique_ptr<State> retired;
    Phase phase = Phase::Open;
    fs::path root, dlcRoot, basePath;
    std::vector<fs::path> packageDirs;
    uint16_t packageCursor = 0;
    fs::directory_iterator entries;
    uint16_t revision = 0;
    Catalog data, failure;
    bool failed = false;
    std::vector<Source> sources;
    std::vector<Chunk> chunks;
    std::vector<Plan> plans;
    std::unordered_map<std::string, uint32_t> pairs;
    std::unordered_map<std::string_view, Keys> keys;
    std::map<fs::path, uint32_t> payloads;
    std::vector<BaseTable> base{
        BaseTable("categoryinfo", true),
        BaseTable("equiptypeinfo", true),
        BaseTable("housingobjectgroupinfo", true),
        BaseTable("gameplayvariableinfo", true),
        BaseTable("knowledgeinfo", true),
        BaseTable("skill", true),
        BaseTable("effectinfo", true),
        BaseTable("missioninfo", true),
        BaseTable("stageinfo", true),
        BaseTable("faction", true),
        BaseTable("factionnode", true),
        BaseTable("conditioninfo", true),
        BaseTable("dropsetinfo", true),
        BaseTable("iteminfo", true),
        BaseTable("levelgimmicksceneobjectinfo", true),
        BaseTable("gimmickinfo", true),
        BaseTable("gameplaytrigger", true),
        BaseTable("housingobjectinfo", true),
        BaseTable("materialmatchinfo", true),
        BaseTable("uimaptextureinfo", true),
        BaseTable("itemuseinfo", true),
        BaseTable("vehicleinfo", true),
        BaseTable("regioninfo", true),
        BaseTable("questinfo", true),
        BaseTable("questgroupinfo", true),
        BaseTable("questgaugeinfo", true),
        // Diff-only base key sets (no string allocation per row)
        BaseTable("itemgroupinfo", false),
        BaseTable("characterinfo", false),
        BaseTable("houseinfo", false),
        BaseTable("entitlementinfo", false),
        BaseTable("platformachievementinfo", false),
        BaseTable("buffinfo", false),
        BaseTable("storeinfo", false),
        BaseTable("specialmode", false),
    };
    std::unordered_map<std::string_view, size_t> baseByName;
    pak::ArchiveIndex baseIndex;
    Header baseHeader;
    uint32_t chunk = 0, file = 0, dir = 0, table = 0, row = 0, ref = 0, verify = 0;
    uint32_t totalFiles = 0, totalRows = 0, decoded = 0, baseSlot = 0;
    uint64_t manifestBytes = 0, headerBytes = 0, pathBytes = 0, edges = 0;
    std::string directory, leaf;
    bool validDirectory = false, reading = false, bodyReady = false;
    Bytes raw;
    std::unique_ptr<uint8_t[]> body;
    pak::BlockCursor block;
    Decoder decode = nullptr;
    KeyMap* currentKeys = nullptr;

    void issue(std::string reason)
    {
        if (data.issues.size() < 128) data.issues.push_back(std::move(reason));
    }
    void fail(const char* reason)
    {
        failed = true;
        failure.issues.emplace_back(reason);
        phase = Phase::Done;
    }

    // Never destroy hundreds of thousands of strings on the refresh frame.
    void retire()
    {
        auto& old = *retired;
        if (!old.data.records.empty()) old.data.records.pop_back();
        else if (!old.data.files.empty()) old.data.files.pop_back();
        else if (!old.base.empty()) old.base.pop_back();
        else if (!old.keys.empty())
        {
            auto it = old.keys.begin();
            if (it->second.ids.empty()) old.keys.erase(it);
            else it->second.ids.erase(it->second.ids.begin());
        }
        else { retired.reset(); phase = Phase::Open; }
    }

    void openNextPackage()
    {
        std::error_code ec;
        while (packageCursor < packageDirs.size())
        {
            const auto& pkgDir = packageDirs[packageCursor];
            sources.emplace_back(pkgDir, true);
            if (!sources.back().stamp.valid)
            {
                issue("Invalid DLC directory");
                ++packageCursor;
                continue;
            }
            entries = fs::directory_iterator(pkgDir, ec);
            if (ec)
            {
                issue("DLC enumeration failed");
                ++packageCursor;
                continue;
            }
            return;
        }
        data.manifestCount = uint32_t(chunks.size());
        if (chunks.empty()) { issue("No numeric DLC manifests found"); phase = Phase::Done; }
        else phase = Phase::Manifests;
    }

    void discover()
    {
        std::error_code ec;
        if (phase == Phase::Open)
        {
            if (root.empty() || !fs::exists(dlcRoot, ec))
            { fail(ec ? "DLC folder unreadable" : "DLC folder absent"); return; }
            sources.emplace_back(dlcRoot, true);
            if (!sources.back().stamp.valid) { fail("Invalid DLC directory"); return; }

            // Discover all dlc_* packages sorted deterministically (dlc_01, dlc_02, ...).
            fs::directory_iterator rootIt(dlcRoot, ec);
            if (ec) { fail("DLC enumeration failed"); return; }
            std::vector<fs::path> found;
            for (; rootIt != fs::directory_iterator{}; rootIt.increment(ec))
            {
                if (ec) { issue("Incomplete DLC directory listing"); break; }
                const auto p = rootIt->path();
                const auto name = p.filename().u8string();
                if (!isDlcPackageName(name)) continue;
                if (fs::is_directory(p, ec) && !ec) found.push_back(p);
            }
            std::sort(found.begin(), found.end());
            if (found.empty()) { fail("DLC folder absent"); return; }
            if (found.size() > 64) found.resize(64);
            packageDirs = std::move(found);
            data.packages.reserve(packageDirs.size());
            for (const auto& p : packageDirs)
            {
                PackageInfo info;
                info.folder = p.filename().u8string();
                readMetaStringAt(p / "meta" / "0.paeid", 0, info.appId);
                readMetaStringAt(p / "meta" / "0.paver", 10, info.version);
                data.packages.push_back(std::move(info));
            }
            packageCursor = 0;
            phase = Phase::Discover;
            openNextPackage();
            return;
        }
        if (entries == fs::directory_iterator{})
        {
            ++packageCursor;
            openNextPackage();
            return;
        }
        const auto path = entries->path();
        entries.increment(ec);
        if (ec) { issue("Incomplete DLC directory listing"); entries = {}; }
        const auto name = path.filename().u8string();
        if (name.empty() || name.size() > 9 || name.find_first_not_of("0123456789") != name.npos) return;
        if (chunks.size() >= 1024) { fail("Too many DLC manifests"); return; }
        sources.emplace_back(path, true);
        if (!sources.back().stamp.valid) { issue("Invalid DLC chunk: " + name); return; }
        const auto manifest = path / "0.pamt";
        if (!fs::exists(manifest, ec) && !ec) { issue("Missing PAMT: " + name); return; }
        chunks.push_back({uint32_t(std::stoul(name)), uint32_t(sources.size()), packageCursor, {}});
        sources.emplace_back(manifest);
    }

    bool manifest(uint32_t id, pak::ArchiveIndex& index)
    {
        const auto& src = sources[id];
        if (!src.stamp.valid || src.stamp.size > (8u << 20) || (manifestBytes += src.stamp.size) > (48u << 20)) return false;
        raw.resize(size_t(src.stamp.size));
        std::ifstream in(src.path, std::ios::binary);
        return in.read(reinterpret_cast<char*>(raw.data()), raw.size()) && pak::ParseIndex(raw, index);
    }

    void loadManifest()
    {
        if (chunk == chunks.size())
        {
            if (!totalFiles) issue(data.manifests ? "DLC manifests contain no files" : "No readable DLC manifests");
            data.files.reserve(totalFiles);
            chunk = 0; phase = Phase::Files;
            return;
        }
        auto& c = chunks[chunk++];
        if (!manifest(c.source, c.index)) { issue("Unreadable or malformed PAMT in chunk " + std::to_string(c.number)); return; }
        if (c.index.files.size() > MaxFiles - totalFiles) { fail("DLC file limit exceeded"); return; }
        totalFiles += uint32_t(c.index.files.size());
        ++data.manifests;
        if (c.packageIdx < data.packages.size()) ++data.packages[c.packageIdx].manifests;
    }

    void addStatic(File& f, uint32_t id)
    {
        const auto dot = leaf.rfind('.');
        if (dot == leaf.npos || leaf.compare(dot, 11, ".staticinfo") != 0) return;
        const auto ext = std::string_view(leaf).substr(dot);
        const bool header = ext == ".staticinfoheader";
        if (!header && ext != ".staticinfobody")
        {
            if (f.status == Status::Indexed) { f.status = Status::Opaque; f.reason = "Not a table pair"; }
            return;
        }
        auto stem = leaf.substr(0, dot);
        for (auto& ch : stem) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        // Strip any ".dlc_<id>" suffix (dlc_01, dlc_02, ...)
        const auto suffixDot = stem.rfind('.');
        if (suffixDot != stem.npos && isDlcPackageName(std::string_view(stem).substr(suffixDot + 1)))
            stem.resize(suffixDot);
        if (stem.empty()) { f.reason = "Missing table name"; f.status = Status::Opaque; return; }
        const auto [it, fresh] = pairs.emplace(f.path.substr(0, f.path.size() - ext.size()), uint32_t(plans.size()));
        const auto first = it->second;
        const bool duplicate = !fresh && (header ? data.tables[first].header : data.tables[first].body) != None;
        if (duplicate) plans[first].duplicate = true;
        if (fresh || duplicate)
        {
            if (plans.size() == MaxTables) { fail("Too many static tables"); return; }
            data.tables.emplace_back();
            data.tables.back().name = std::move(stem);
            plans.push_back({chunk, duplicate, {}});
        }
        auto& t = duplicate ? data.tables.back() : data.tables[first];
        (header ? t.header : t.body) = id;
    }

    void indexFile()
    {
        if (chunk == chunks.size()) { phase = Phase::Headers; return; }
        auto& c = chunks[chunk];
        const auto& index = c.index;
        if (file == index.files.size())
        {
            c.index = {}; pairs.clear(); file = dir = 0; ++chunk;
            return;
        }
        const auto& entry = index.files[file];
        bool covered = false;
        if (dir < index.directories.size())
        {
            const auto& d = index.directories[dir];
            if (file >= d.firstFile + d.fileCount) { ++dir; return; }
            if (file == d.firstFile) validDirectory = pak::DirectoryName(index, d.nameOffset, directory) && (directory.empty() || safePath(directory));
            covered = file >= d.firstFile && validDirectory;
        }
        ++file;
        auto& f = data.files.emplace_back(metadata(c.number, c.packageIdx, entry));
        if (!covered || !pak::FileName(index, entry, leaf) || !safePath(leaf) || leaf.find('/') != leaf.npos)
        {
            if (f.status != Status::Encrypted) f.status = Status::Unsupported;
            f.reason = "Invalid archive name or directory range";
            return;
        }
        if ((pathBytes += directory.size() + leaf.size() + 1) > (128u << 20)) { fail("Archive path budget exceeded"); return; }
        f.path.reserve(directory.size() + leaf.size() + 1);
        if (!directory.empty()) { f.path = directory; f.path += '/'; }
        f.path += leaf;
        addStatic(f, uint32_t(data.files.size() - 1));
    }

    // Payload paths come from physical chunk enumeration and numeric PAZ indices,
    // never from virtual archive strings. Cache stamps, not open file handles.
    const Source* range(const fs::path& folderPath, const File& f)
    {
        const auto p = folderPath / (std::to_string(f.paz) + ".paz");
        const auto [it, fresh] = payloads.emplace(p, uint32_t(sources.size()));
        if (fresh) sources.emplace_back(p);
        const auto& src = sources[it->second];
        return src.stamp.valid && uint64_t(f.offset) + f.stored <= src.stamp.size ? &src : nullptr;
    }

    bool read(const fs::path& dirPath, const File& f, Bytes* header)
    {
        const auto limit = header ? MaxHeader : MaxBody;
        if (f.status != Status::Indexed || !f.size || !f.stored || f.size > limit || f.stored > limit) return false;
        const auto* src = range(dirPath, f);
        if (!src) return false;
        std::ifstream in(src->path, std::ios::binary);
        if (!in.seekg(f.offset)) return false;
        raw.resize(f.stored);
        if (!in.read(reinterpret_cast<char*>(raw.data()), f.stored)) return false;
        if (header) return pak::DecodePlain(f.comp, raw.data(), raw.size(), f.size, *header);
        if (f.comp == 2) body.reset(new uint8_t[f.size]);
        block = {};
        return true;
    }

    fs::path tablePath() const { return sources[chunks[plans[table].chunk].source].path.parent_path(); }

    void header()
    {
        if (table == plans.size())
        {
            data.records.reserve(totalRows);
            if (!supportedBodyRevision(revision)) issue("Body decoders require PE revision 4014 or 4090");
            table = 0; phase = Phase::Rows; return;
        }
        auto& t = data.tables[table];
        auto& plan = plans[table];
        auto& h = plan.header;
        auto reject = [&](Status status, const char* why) {
            t.status = status; t.reason = why;
            for (auto id : {t.header, t.body}) if (id != None && data.files[id].status == Status::Indexed)
            { data.files[id].status = Status::Opaque; data.files[id].reason = why; }
            h = {}; ++table;
        };
        if (plan.duplicate) return reject(Status::Opaque, "Ambiguous duplicate table files");
        if (t.header == None) return reject(Status::Opaque, "No paired header");
        auto& hf = data.files[t.header];
        if (hf.status != Status::Indexed) return reject(hf.status, hf.reason.c_str());
        if (h.bytes.empty())
        {
            if ((headerBytes += hf.size) > (32u << 20)) return reject(Status::Unsupported, "Header budget exceeded");
            if (!read(tablePath(), hf, &h.bytes)) return reject(Status::Opaque, "Header unavailable or malformed");
            if (h.empty())
            {
                hf.status = t.status = Status::Header;
                t.reason = t.body == None ? "Empty header; no body" : "Empty header";
                hf.reason = t.reason;
                ++table; return;
            }
            if (t.body == None) return reject(Status::Opaque, "No paired body");
            const auto& bf = data.files[t.body];
            if (bf.status != Status::Indexed) return reject(bf.status, bf.reason.c_str());
            if (!range(tablePath(), bf)) return reject(Status::Opaque, "Missing or truncated PAZ body");
        }
        if (h.next(data.files[t.body].size)) return;
        if (h.successes != 1) return reject(Status::Opaque, h.successes ? "Ambiguous header widths" : "Invalid header layout, name or body span");
        if (h.rows.size() > MaxRows - totalRows) return reject(Status::Unsupported, "Catalog row limit exceeded");
        t.count = uint32_t(h.rows.size());
        totalRows += t.count;
        keys[t.name].count += t.count;
        hf.status = t.status = Status::Header;
        ++table;
    }

    void records()
    {
        if (table == plans.size())
        {
            Bytes{}.swap(raw); file = dir = row = 0;
            phase = Phase::Base;
            return;
        }
        auto& t = data.tables[table];
        auto& h = plans[table].header;
        if (!t.count) { ++table; return; }
        auto& bf = data.files[t.body];
        if (!reading)
        {
            reading = true;
            t.first = uint32_t(data.records.size());
            auto& lookup = keys.at(t.name);
            currentKeys = &lookup.ids;
            if (currentKeys->empty()) currentKeys->reserve(lookup.count);
            // Known body formats use only narrow keys, even when a wide value would fit.
            decode = supportedBodyRevision(revision) && h.acceptedKeyWidth != 8 ? decoder(t.name) : nullptr;
            if (!decode) t.reason = supportedBodyRevision(revision) ? "Header only" : "Unsupported PE";
            else if (!read(tablePath(), bf, nullptr)) { decode = nullptr; t.reason = "Body unavailable or over limit"; }
            bodyReady = !decode || !bf.comp;
            return;
        }
        if (!bodyReady)
        {
            const auto result = block.Step(raw.data(), raw.size(), body.get(), bf.size);
            if (result == pak::BlockResult::More) return;
            if (result == pak::BlockResult::Invalid) { decode = nullptr; t.reason = "Invalid LZ4 body"; }
            bodyReady = true;
        }
        if (row == t.count)
        {
            if (decoded) t.status = bf.status = Status::Decoded;
            else { bf.status = Status::Opaque; if (t.reason.empty()) t.reason = "No rows decoded"; }
            if (decoded && decoded != t.count) t.reason = "Some rows header only";
            bf.reason = t.reason;
            body.reset(); h = {}; row = decoded = 0; reading = false; ++table;
            return;
        }
        const auto& src = h.rows[row];
        const auto id = uint32_t(data.records.size());
        auto& r = data.records.emplace_back();
        r.table = table; r.row = row++; r.key = src.key; r.name = src.name;
        r.headerOffset = src.header; r.bodyOffset = src.offset; r.bodySize = src.size;
        const auto [it, unique] = currentKeys->emplace(r.key, id);
        if (!unique) it->second = None;
        if (!decode) { r.reason = t.reason; return; }
        const auto* bytes = bf.comp ? body.get() : raw.data();
        if (decode(t.name, bytes + src.offset, src.size, r))
        {
            ++decoded; r.status = Status::Decoded;
            if ((edges += r.detail.refs.size() + r.detail.fields.size()) > 2000000) fail("Detail budget exceeded");
        }
        else if (r.reason.empty()) r.reason = "Header only";
    }

    void baseLabels()
    {
        const auto& path = basePath;
        if (!reading)
        {
            reading = true;
            if (!supportedBodyRevision(revision) || data.records.empty()) { phase = Phase::Resolve; return; }
            baseByName.clear();
            for (size_t i = 0; i < base.size(); ++i) baseByName[base[i].name] = i;
            sources.emplace_back(path / "0.pamt");
            if (!manifest(uint32_t(sources.size() - 1), baseIndex)) { phase = Phase::Resolve; return; }
            data.baseDiffReady = true;
        }
        if (dir < baseIndex.directories.size())
        {
            const auto& d = baseIndex.directories[dir];
            if (!file) validDirectory = pak::DirectoryName(baseIndex, d.nameOffset, directory) && directory == Bin;
            if (!validDirectory || file == d.fileCount) { file = 0; ++dir; return; }
            const auto& f = baseIndex.files[d.firstFile + file++];
            if (!pak::FileName(baseIndex, f, leaf)) return;
            const std::string_view name(leaf);
            const auto dot = name.find('.');
            if (dot == name.npos) return;
            const auto it = baseByName.find(name.substr(0, dot));
            if (it == baseByName.end()) return;
            auto& b = base[it->second];
            const auto ext = name.substr(dot);
            if (ext == ".staticinfoheader") { b.duplicate |= b.found; b.found = true; b.header = metadata(8, 0, f); }
            if (ext == ".staticinfobody") { b.duplicate |= b.paired; b.paired = true; b.body = metadata(8, 0, f); }
            return;
        }
        if (baseSlot == base.size()) { baseIndex = {}; Bytes{}.swap(raw); row = ref = 0; phase = Phase::Resolve; return; }
        auto& b = base[baseSlot];
        if (baseHeader.bytes.empty())
        {
            if (!b.found || !b.paired || b.duplicate || b.body.status != Status::Indexed ||
                b.header.size > MaxHeader || !read(path, b.header, &baseHeader.bytes))
            {
                ++baseSlot;
                return;
            }
            if (baseHeader.empty())
            {
                b.parsed = true;
                baseHeader = {};
                ++baseSlot;
                return;
            }
        }
        if (baseHeader.next(b.body.size)) return;
        if (baseHeader.successes == 1)
        {
            if (file == 0)
            {
                b.parsed = true;
                b.keySet.reserve(baseHeader.rows.size());
                if (b.keepLabels) b.labels.reserve(baseHeader.rows.size());
            }
            if (file < baseHeader.rows.size())
            {
                const auto& entry = baseHeader.rows[file++];
                b.keySet.insert(entry.key);
                if (b.keepLabels)
                {
                    const auto [it, unique] = b.labels.try_emplace(entry.key, entry.name);
                    if (!unique) it->second.clear();
                }
                return;
            }
        }
        file = 0;
        baseHeader = {}; ++baseSlot;
    }

    void resolve()
    {
        if (row == data.records.size()) { phase = Phase::Items; row = 0; return; }
        auto& r = data.records[row];
        if (ref == 0 && data.baseDiffReady && r.table < data.tables.size())
        {
            const auto& tname = data.tables[r.table].name;
            const auto bit = baseByName.find(tname);
            if (bit != baseByName.end())
            {
                const auto& bt = base[bit->second];
                if (bt.parsed)
                {
                    if (bt.keySet.count(r.key)) r.origin = Origin::SharedWithBase;
                    else { r.origin = Origin::NewInDlc; ++data.tables[r.table].newCount; }
                }
                else if (!bt.found)
                {
                    r.origin = Origin::NewInDlc;
                    ++data.tables[r.table].newCount;
                }
            }
        }
        if (ref == r.detail.refs.size()) { ref = 0; ++row; return; }
        auto& link = r.detail.refs[ref++];
        if (link.target != None) return; // reverse membership already resolved
        const std::string_view canonicalTable = tableAlias(link.table);
        auto targetTable = keys.find(link.table);
        if (targetTable == keys.end() && canonicalTable != link.table) targetTable = keys.find(canonicalTable);
        if (targetTable != keys.end())
        {
            const auto& ids = targetTable->second.ids;
            const auto it = ids.find(link.key);
            if (it != ids.end())
            {
                link.target = it->second;
                if (link.target == None) return;
                const auto& srcTable = data.tables[r.table].name;
                if (link.table == "iteminfo" && link.label == "Member" &&
                    srcTable == "itemgroupinfo" && keys.at("itemgroupinfo").ids.at(r.key) == row)
                {
                    auto& refs = data.records[link.target].detail.refs;
                    unsigned count = 0;
                    for (const auto& old : refs)
                    {
                        if (old.label != "Group member of") continue;
                        if (old.target == row) return;
                        ++count;
                    }
                    if (count == 64) { issue("Item group membership limit exceeded"); return; }
                    refs.push_back({"Group member of", "itemgroupinfo", r.key, row, {}});
                }
                else if (link.table == "housingobjectinfo" && link.label == "Member" &&
                         srcTable == "housingobjectgroupinfo" && keys.at("housingobjectgroupinfo").ids.at(r.key) == row)
                {
                    auto& targetRec = data.records[link.target];
                    auto& refs = targetRec.detail.refs;
                    bool exists = false;
                    for (const auto& old : refs)
                        if (old.table == "housingobjectgroupinfo" && old.key == r.key) { exists = true; break; }
                    if (!exists) refs.push_back({"Housing group", "housingobjectgroupinfo", r.key, row, {}});
                    if (targetRec.detail.categoryGroup == None)
                    {
                        targetRec.detail.categoryGroup = row;
                        browse::CategoryLabel(targetRec.detail.categoryLabel, r.name, "housingobjectinfo");
                    }
                }
                return;
            }
        }
        auto bit = baseByName.find(canonicalTable);
        if (bit != baseByName.end())
        {
            const auto& bt = base[bit->second];
            if (bt.keepLabels)
            {
                const auto it = bt.labels.find(link.key);
                if (it != bt.labels.end()) link.baseName = it->second;
            }
        }
    }

    void advance()
    {
        switch (phase)
        {
        case Phase::Retire: retire(); break;
        case Phase::Open: case Phase::Discover: discover(); break;
        case Phase::Manifests: loadManifest(); break;
        case Phase::Files: indexFile(); break;
        case Phase::Headers: header(); break;
        case Phase::Rows: records(); break;
        case Phase::Base: baseLabels(); break;
        case Phase::Resolve: resolve(); break;
        case Phase::Items:
            if (row == data.records.size()) { row = 0; phase = Phase::Icons; break; }
            if (supportedBodyRevision(revision) && data.tables[data.records[row].table].name == "iteminfo")
                ResolveItemDetails(data.records, data.records[row]);
            ++row;
            break;
        case Phase::Icons:
            if (row == data.records.size()) { row = 0; phase = Phase::Verify; break; }
            {
                // One pass: publish the first resolved sprite on every record, so
                // row rendering never rescans references.
                const auto& r = data.records[row];
                if (r.status == Status::Decoded && r.detail.icon.empty())
                    if (const char* sprite = browse::IconName(data, r))
                        data.records[row].detail.icon = sprite;
            }
            ++row;
            break;
        case Phase::Verify:
            if (verify == sources.size()) phase = Phase::Done;
            else if (!sources[verify++].unchanged()) fail("Archive changed during load; refresh required");
            break;
        default: break;
        }
    }
};

Loader::Loader() = default;
Loader::~Loader() = default;

void Loader::Start(const fs::path& gameRoot, uint16_t revision)
{
    ++generation_;
    auto old = std::move(state_);
    state_ = std::make_unique<State>();
    if (old && old->retired) state_->retired = std::move(old->retired);
    else state_->retired = std::move(old);
    state_->root = gameRoot;
    state_->dlcRoot = gameRoot / "dlc";
    state_->revision = revision;
    state_->basePath = gameRoot / "0008";
    state_->phase = state_->retired ? State::Phase::Retire : State::Phase::Open;
}

void Loader::Step()
{
    if (!Busy()) return;
    const auto until = Clock::now() + std::chrono::microseconds(1300);
    try
    {
        do { state_->advance(); } while (Busy() && Clock::now() < until);
    }
    catch (const std::exception&) { state_->fail("Catalog load failed; no partial generation published"); }
}

bool Loader::Busy() const { return state_ && state_->phase != State::Phase::Done; }
const Catalog* Loader::Get() const
{
    if (!state_ || Busy()) return nullptr;
    return state_->failed ? &state_->failure : &state_->data;
}
uint64_t Loader::Generation() const { return generation_; }

unsigned Loader::Progress() const
{
    if (!state_) return 0;
    const auto& s = *state_;
    using Phase = State::Phase;
    switch (s.phase)
    {
    case Phase::Manifests: return 1 + 4 * s.chunk / s.data.manifestCount;
    case Phase::Files: return 5 + unsigned(35 * s.data.files.size() / (s.totalFiles + 1));
    case Phase::Headers: return 40 + unsigned(10 * s.table / (s.plans.size() + 1));
    case Phase::Rows: return 50 + unsigned(30 * s.data.records.size() / (s.totalRows + 1));
    case Phase::Base: return 80 + unsigned(5 * s.baseSlot / (s.base.size() + 1));
    case Phase::Resolve: return 85 + 9 * s.row / (s.totalRows + 1);
    case Phase::Items: return 94 + 5 * s.row / (s.totalRows + 1);
    case Phase::Icons: return 99;
    case Phase::Verify: return 99;
    case Phase::Done: return 100;
    default: return 0;
    }
}
}
