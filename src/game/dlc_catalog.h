#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace trinity::game::dlc
{
    inline constexpr uint32_t None = UINT32_MAX;
    enum class Status { Indexed, Header, Decoded, Opaque, Unsupported, Encrypted };

    struct File
    {
        std::string path;
        uint32_t chunk = 0, paz = 0, indexOffset = 0, offset = 0, stored = 0, size = 0;
        uint8_t comp = 0;
        Status status = Status::Indexed;
        std::string reason;
    };

    struct Field { std::string label, value; };
    struct Reference
    {
        std::string label, table;
        uint64_t key = 0;
        uint32_t target = None; // record ID, only for a unique table/key match
        std::string baseName; // optional base-only label, never a DLC target
    };
    struct Detail
    {
        std::vector<Field> fields;
        std::vector<Reference> refs;
        std::string category, icon, localName;
    };

    struct Record
    {
        std::string name;
        uint32_t table = None;
        uint64_t key = 0;
        uint32_t row = 0; // archive ordinal, not a runtime index
        uint32_t headerOffset = 0, bodyOffset = 0, bodySize = 0; // decoded streams
        Status status = Status::Header;
        std::string reason;
        Detail detail;
    };

    struct Table
    {
        std::string name;
        uint32_t header = None, body = None; // file IDs
        uint32_t first = 0, count = 0; // contiguous range of records
        Status status = Status::Indexed;
        std::string reason;
    };

    struct Catalog
    {
        std::vector<File> files;
        std::vector<Table> tables;
        std::vector<Record> records;
        std::vector<std::string> issues;
        uint32_t manifests = 0, manifestCount = 0; // parsed / discovered
    };

    // Single-threaded. Start invalidates all IDs and pointers from the previous
    // generation. Step advances a bounded slice; Get publishes only on completion.
    class Loader
    {
    public:
        Loader();
        ~Loader();
        Loader(const Loader&) = delete;
        Loader& operator=(const Loader&) = delete;

        void Start(const std::filesystem::path& gameRoot, uint16_t revision);
        void Step();
        bool Busy() const;
        const Catalog* Get() const;
        uint64_t Generation() const;
        unsigned Progress() const;

    private:
        struct State;
        std::unique_ptr<State> state_;
        uint64_t generation_ = 0;
    };
}
