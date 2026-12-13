#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace trinity::game::pak
{
    struct IndexFile
    {
        uint32_t indexOffset = 0, nameOffset = 0, offset = 0, stored = 0, size = 0;
        uint16_t paz = 0;
        uint8_t comp = 0, flag = 0;
    };

    struct IndexDirectory
    {
        uint32_t nameOffset = 0, firstFile = 0, fileCount = 0;
    };

    struct ArchiveIndex
    {
        std::vector<uint8_t> directoryNames, fileNames;
        std::vector<std::string> extensions;
        std::vector<IndexFile> files;
        std::vector<IndexDirectory> directories;
        bool compactNames = false;
    };

    bool ParseIndex(const std::vector<uint8_t>& bytes, ArchiveIndex& out);
    bool DirectoryName(const ArchiveIndex& index, uint32_t offset, std::string& out);
    bool FileName(const ArchiveIndex& index, const IndexFile& file, std::string& out);
    bool ValidNameUtf8(std::string_view name);
    enum class BlockResult { More, Done, Invalid };
    // Keep both buffers alive and unchanged between slices of one raw LZ4 block.
    struct BlockCursor
    {
        size_t input = 0, output = 0, remaining = 0, distance = 0;
        uint8_t token = 0;
        enum Phase { Token, LiteralLength, Literals, Offset, MatchLength, Match } phase = Token;
        BlockResult Step(const uint8_t* src, size_t stored, uint8_t* dst, size_t size);
    };
    bool DecodeBlock(const uint8_t* src, size_t stored, uint8_t* dst, size_t size);
    bool DecodePlain(uint8_t comp, const uint8_t* source, size_t stored,
                     uint32_t size, std::vector<uint8_t>& out);
}
