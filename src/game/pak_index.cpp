#include "pak_index.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <string_view>

namespace trinity::game::pak
{
namespace
{
bool Range(size_t size, size_t offset, size_t length) { return offset <= size && length <= size - offset; }
uint16_t U16(const uint8_t* p) { return uint16_t(p[0] | (uint16_t(p[1]) << 8)); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }

}

BlockResult BlockCursor::Step(const uint8_t* src, size_t stored, uint8_t* dst, size_t size)
{
    if ((!src && stored) || (!dst && size) || input > stored || output > size) return BlockResult::Invalid;
    // Limit both bytes and sequences. Even long runs of length extensions or
    // overlapping matches can yield without restarting the block.
    size_t budget = 128 * 1024;
    for (unsigned n = 0; n < 16384 && budget; ++n)
    {
        switch (phase)
        {
        case Token:
            if (input == stored) return output == size ? BlockResult::Done : BlockResult::Invalid;
            token = src[input++];
            remaining = token >> 4;
            phase = remaining == 15 ? LiteralLength : Literals;
            break;
        case LiteralLength:
        case MatchLength:
            if (input == stored || remaining > size - output || src[input] > size - output - remaining)
                return BlockResult::Invalid;
            remaining += src[input];
            if (src[input++] != 255) phase = phase == LiteralLength ? Literals : Match;
            break;
        case Literals:
        {
            if (remaining > stored - input || remaining > size - output) return BlockResult::Invalid;
            const size_t part = (std::min)(budget, remaining);
            if (part) std::memcpy(dst + output, src + input, part);
            budget -= part; remaining -= part; input += part; output += part;
            if (input == stored) return output == size ? BlockResult::Done : BlockResult::Invalid;
            if (!remaining) phase = Offset;
            break;
        }
        case Offset:
            if (stored - input < 2 || size - output < 4 || (token & 15u) > size - output - 4)
                return BlockResult::Invalid;
            distance = U16(src + input);
            input += 2;
            if (!distance || distance > output) return BlockResult::Invalid;
            remaining = (token & 15u) + 4;
            phase = remaining == 19 ? MatchLength : Match;
            break;
        case Match:
        {
            if (!distance || distance > output || remaining > size - output) return BlockResult::Invalid;
            const size_t part = (std::min)(budget, remaining);
            auto* to = dst + output;
            // Grow a repeated pattern from the already written prefix, without
            // overlapping memcpy or reading uninitialized output.
            size_t copied = (std::min)(distance, part);
            std::memcpy(to, to - distance, copied);
            while (copied < part)
            {
                const auto next = (std::min)(copied, part - copied);
                std::memcpy(to + copied, to, next);
                copied += next;
            }
            budget -= part; output += part; remaining -= part;
            if (!remaining) phase = Token;
            break;
        }
        }
    }
    return BlockResult::More;
}

bool DecodeBlock(const uint8_t* src, size_t stored, uint8_t* dst, size_t size)
{
    BlockCursor cursor;
    BlockResult result;
    do { result = cursor.Step(src, stored, dst, size); } while (result == BlockResult::More);
    return result == BlockResult::Done;
}

namespace
{

bool Reconstruct(const std::vector<uint8_t>& blob, uint32_t offset, bool compact, std::string& out)
{
    out.clear();
    std::array<std::string_view, 128> parts{};
    size_t count = 0;
    while (true)
    {
        if (count == parts.size()) return false;
        const size_t node = offset;
        uint32_t distance = 0;
        if (compact)
        {
            unsigned shift = 0;
            for (;;) {
                if (offset >= blob.size() || shift > 28) return false;
                const uint8_t b = blob[offset++];
                if (shift == 28 && (b & 0xF0)) return false;
                distance |= uint32_t(b & 0x7F) << shift;
                if (!(b & 0x80)) break;
                shift += 7;
            }
            if (offset >= blob.size()) return false;
            const uint8_t len = blob[offset++];
            if (!Range(blob.size(), offset, len)) return false;
            parts[count++] = {reinterpret_cast<const char*>(blob.data() + offset), len};
        }
        else
        {
            if (!Range(blob.size(), offset, 5)) return false;
            const uint32_t parent = U32(blob.data() + offset);
            const uint8_t len = blob[offset + 4];
            if (!Range(blob.size(), offset + 5, len)) return false;
            parts[count++] = {reinterpret_cast<const char*>(blob.data() + offset + 5), len};
            if (parent == UINT32_MAX) break;
            if (parent >= node) return false;
            offset = parent;
            continue;
        }
        if (!distance) break;
        if (distance > node) return false;
        offset = static_cast<uint32_t>(node - distance);
    }
    size_t total = 0;
    for (size_t i = 0; i < count; ++i) total += parts[i].size();
    if (total > 32768) return false;
    out.reserve(total);
    for (size_t i = count; i; --i) out.append(parts[i - 1]);
    return ValidNameUtf8(out) && out.find('\0') == std::string::npos;
}
}

bool ValidNameUtf8(std::string_view s)
{
    size_t i = 0;
    while (i < s.size())
    {
        const uint8_t c = static_cast<uint8_t>(s[i++]);
        if (c < 0x80) continue;
        const unsigned n = c >= 0xF0 && c <= 0xF4 ? 3 : c >= 0xE0 && c <= 0xEF ? 2 : c >= 0xC2 && c <= 0xDF ? 1 : 99;
        if (n == 99 || i + n > s.size()) return false;
        const uint8_t first = static_cast<uint8_t>(s[i]);
        if ((c == 0xE0 && first < 0xA0) || (c == 0xED && first >= 0xA0) ||
            (c == 0xF0 && first < 0x90) || (c == 0xF4 && first >= 0x90)) return false;
        for (unsigned j = 0; j < n; ++j) if ((static_cast<uint8_t>(s[i++]) & 0xC0) != 0x80) return false;
    }
    return true;
}

bool ParseIndex(const std::vector<uint8_t>& bytes, ArchiveIndex& out)
{
    ArchiveIndex parsed;
    if (bytes.size() < 12 || bytes.size() > (64u << 20)) return false;
    const uint32_t pazCount = U32(bytes.data() + 4);
    size_t at = 12;
    if (pazCount > (bytes.size() - at) / 12) return false;
    at += size_t(pazCount) * 12;
    auto readBlob = [&](std::vector<uint8_t>& blob) {
        if (!Range(bytes.size(), at, 4)) return false;
        const uint32_t len = U32(bytes.data() + at); at += 4;
        if (!Range(bytes.size(), at, len)) return false;
        blob.assign(bytes.begin() + at, bytes.begin() + at + len); at += len;
        return true;
    };
    if (!readBlob(parsed.directoryNames) || !readBlob(parsed.fileNames) || !Range(bytes.size(), at, 4)) return false;
    parsed.compactNames = !parsed.directoryNames.empty() && parsed.directoryNames[0] != 0xFF;
    const uint32_t dirs = U32(bytes.data() + at); at += 4;
    if (dirs > 65536 || dirs > (bytes.size() - at) / 16) return false;
    parsed.directories.reserve(dirs);
    for (uint32_t i = 0; i < dirs; ++i, at += 16)
        parsed.directories.push_back({U32(bytes.data() + at + 4), U32(bytes.data() + at + 8), U32(bytes.data() + at + 12)});
    if (!Range(bytes.size(), at, 4)) return false;
    const uint32_t files = U32(bytes.data() + at); at += 4;
    if (files > 1000000 || files > (bytes.size() - at) / 20) return false;
    parsed.files.reserve(files);
    for (uint32_t i = 0; i < files; ++i, at += 20)
        parsed.files.push_back({static_cast<uint32_t>(at), U32(bytes.data() + at), U32(bytes.data() + at + 4), U32(bytes.data() + at + 8), U32(bytes.data() + at + 12), U16(bytes.data() + at + 16), bytes[at + 18], bytes[at + 19]});
    // Empty compact chunks lack the root fragment used to distinguish formats.
    // Their extension table still follows the zero file count.
    if (!dirs && !files && parsed.directoryNames.empty() && parsed.fileNames.empty() && at < bytes.size())
        parsed.compactNames = true;
    if (parsed.compactNames)
    {
        if (!Range(bytes.size(), at, 4)) return false;
        const uint32_t extSize = U32(bytes.data() + at); at += 4;
        if (extSize > 65536 || !Range(bytes.size(), at, extSize)) return false;
        size_t start = at;
        for (size_t i = 0; i < extSize; ++i)
        {
            if (bytes[at + i]) continue;
            if (parsed.extensions.size() >= 256 || at + i - start > 255) return false;
            parsed.extensions.emplace_back(reinterpret_cast<const char*>(bytes.data() + start), at + i - start);
            start = at + i + 1;
        }
        if (start != at + extSize) return false;
        at += extSize;
    }
    if (at != bytes.size()) return false;
    uint32_t end = 0;
    for (const auto& dir : parsed.directories)
    {
        if (uint64_t(dir.firstFile) + dir.fileCount > files) return false;
        if (!dir.fileCount) continue;
        if (dir.firstFile < end) return false;
        end = dir.firstFile + dir.fileCount;
    }
    out = std::move(parsed);
    return true;
}

bool DirectoryName(const ArchiveIndex& index, uint32_t offset, std::string& out)
{
    return Reconstruct(index.directoryNames, offset, index.compactNames, out);
}

bool FileName(const ArchiveIndex& index, const IndexFile& file, std::string& out)
{
    if (!Reconstruct(index.fileNames, file.nameOffset, index.compactNames, out)) return false;
    if (index.compactNames)
    {
        if (file.flag >= index.extensions.size()) return false;
        out += index.extensions[file.flag];
    }
    return ValidNameUtf8(out);
}

bool DecodePlain(uint8_t comp, const uint8_t* source, size_t stored, uint32_t size, std::vector<uint8_t>& out)
{
    out.clear();
    if ((stored && !source) || (comp != 0 && comp != 2) ||
        size > 128u * 1024u * 1024u || stored > 64u * 1024u * 1024u) return false;
    std::vector<uint8_t> decoded;
    if ((comp & 15) == 0)
    {
        if (stored != size) return false;
        if (size) decoded.assign(source, source + stored);
    }
    else
    {
        decoded.resize(size);
        if (!DecodeBlock(source, stored, decoded.data(), decoded.size())) return false;
    }
    out = std::move(decoded);
    return true;
}
}
