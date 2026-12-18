#include "pak.h"
#include "pak_index.h"

#include <Windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <unordered_map>

#include "../core/logger.h"

namespace trinity::game::pak
{
    namespace
    {
        constexpr uint8_t kCompMethodMask = 0x0F;
        constexpr uint8_t kCompEncrypted  = 0x30;

        struct Manifest
        {
            bool valid = false;
            ArchiveIndex index;
            std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> dirIndex;
        };

        std::wstring g_root;
        bool g_rootResolved = false;
        bool g_rootOk = false;
        std::unordered_map<int, Manifest> g_cache;

        bool ChunkPamtExists(const std::wstring& root, int chunk)
        {
            wchar_t p[MAX_PATH];
            swprintf_s(p, L"%s%04d\\0.pamt", root.c_str(), chunk);
            return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
        }

        void ResolveRoot()
        {
            if (g_rootResolved) return;
            g_rootResolved = true;
            wchar_t exe[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            std::wstring dir(exe);
            const size_t slash = dir.find_last_of(L"\\/");
            if (slash == std::wstring::npos) return;
            dir.resize(slash + 1);
            std::wstring parent = dir;
            parent.pop_back();
            const size_t p = parent.find_last_of(L"\\/");
            if (p != std::wstring::npos) parent.resize(p + 1);
            if (ChunkPamtExists(dir, 12)) { g_root = dir; g_rootOk = true; }
            else if (ChunkPamtExists(parent, 12)) { g_root = parent; g_rootOk = true; }
            if (!g_rootOk) LOG_ERR("pak: could not locate chunk folders near the game exe.");
        }

        bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out)
        {
            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            LARGE_INTEGER sz{};
            const bool sized = GetFileSizeEx(h, &sz) && sz.QuadPart >= 0 && sz.QuadPart <= 64 * 1024 * 1024;
            if (!sized) { CloseHandle(h); return false; }
            out.resize(static_cast<size_t>(sz.QuadPart));
            DWORD got = 0;
            const bool ok = out.empty() || (::ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size());
            CloseHandle(h);
            return ok;
        }

        Manifest* GetManifest(int chunk)
        {
            auto it = g_cache.find(chunk);
            if (it != g_cache.end()) return it->second.valid ? &it->second : nullptr;
            Manifest& manifest = g_cache[chunk];
            wchar_t path[MAX_PATH];
            swprintf_s(path, L"%s%04d\\0.pamt", g_root.c_str(), chunk);
            std::vector<uint8_t> bytes;
            if (!ReadWholeFile(path, bytes) || !ParseIndex(bytes, manifest.index)) return nullptr;
            manifest.valid = true;
            return &manifest;
        }
        bool ReadPazRangeAtRoot(const std::wstring& root, int chunk, uint16_t pazIdx, uint32_t offset, uint32_t len, std::vector<uint8_t>& out)
        {
            wchar_t p[MAX_PATH];
            swprintf_s(p, L"%s%04d\\%u.paz", root.c_str(), chunk, static_cast<unsigned>(pazIdx));
            HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            LARGE_INTEGER size{}, at{}; at.QuadPart = offset;
            const bool valid = GetFileSizeEx(h, &size) && size.QuadPart >= 0 && uint64_t(offset) + len <= uint64_t(size.QuadPart) && SetFilePointerEx(h, at, nullptr, FILE_BEGIN);
            if (!valid) { CloseHandle(h); return false; }
            out.resize(len);
            DWORD got = 0;
            const bool ok = !len || (::ReadFile(h, out.data(), len, &got, nullptr) && got == len);
            CloseHandle(h);
            return ok;
        }

        const IndexFile* Find(Manifest& m, const char* dirPath, const char* fileName, bool dlc)
        {
            auto [dir, inserted] = m.dirIndex.try_emplace(dirPath);
            auto& names = dir->second;
            if (inserted)
            {
                std::string name;
                for (const auto& d : m.index.directories)
                {
                    if (!DirectoryName(m.index, d.nameOffset, name) || name != dirPath) continue;
                    names.reserve(d.fileCount);
                    for (uint32_t i = d.firstFile; i < d.firstFile + d.fileCount; ++i)
                    {
                        if (!FileName(m.index, m.index.files[i], name)) continue;
                        auto entry = names.emplace(name, i);
                        if (dlc && !entry.second) entry.first->second = UINT32_MAX;
                    }
                    if (!dlc) break;
                }
            }
            const auto it = names.find(fileName);
            return it == names.end() || it->second == UINT32_MAX ? nullptr : &m.index.files[it->second];
        }

        bool Payload(const std::wstring& root, int chunk, const IndexFile& f, std::vector<uint8_t>& out)
        {
            const uint8_t method = f.comp & kCompMethodMask;
            if ((f.comp & kCompEncrypted) || method > 2 || f.stored > (128u << 20) || f.size > (128u << 20)) return false;
            std::vector<uint8_t> raw;
            if (!ReadPazRangeAtRoot(root, chunk, f.paz, f.offset, f.stored, raw)) return false;
            if (method == 0 || (method == 1 && f.stored == f.size))
            {
                out = std::move(raw);
                return true;
            }
            // DDS blocks leave their first 128 bytes outside the LZ4 stream.
            const size_t prefix = method == 1 ? 128 : 0;
            if (raw.size() <= prefix || f.size <= prefix) return false;
            std::vector<uint8_t> decoded(f.size);
            if (prefix) memcpy(decoded.data(), raw.data(), prefix);
            if (!DecodeBlock(raw.data() + prefix, raw.size() - prefix, decoded.data() + prefix, f.size - prefix)) return false;
            out = std::move(decoded);
            return true;
        }
    } // namespace

    bool HaveGameRoot()
    {
        ResolveRoot();
        return g_rootOk;
    }

    bool ReadFile(int chunk, const char* dirPath, const char* fileName,
                  std::vector<uint8_t>& out, bool optional)
    {
        ResolveRoot();
        if (!g_rootOk) return false;

        Manifest* m = GetManifest(chunk);
        if (!m) { LOG_ERR("pak: chunk %d manifest parse failed.", chunk); return false; }

        const auto* file = Find(*m, dirPath, fileName, false);
        if (!file)
        {
            if (!optional) LOG_ERR("pak: file '%s/%s' not found.", dirPath, fileName);
            return false;
        }
        if (Payload(g_root, chunk, *file, out)) return true;
        LOG_ERR("pak: read/decode failed for '%s/%s' (comp %u).", dirPath, fileName, file->comp);
        return false;
    }

    bool ReadDlcIcon(const char* fileName, std::vector<uint8_t>& out)
    {
        if (!fileName || strpbrk(fileName, "\\/:") || !HaveGameRoot()) return false;
        const std::string_view name(fileName);
        if (name.size() <= 4 || name.substr(name.size() - 4) != ".dds") return false;
        struct DlcIconSource
        {
            std::wstring root;
            Manifest manifest;
        };
        static std::vector<DlcIconSource> sources = [] {
            std::vector<DlcIconSource> list;
            const std::wstring dlcBase = g_root + L"dlc\\";
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((dlcBase + L"dlc_*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE)
            {
                std::vector<std::wstring> folders;
                do
                {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                        folders.emplace_back(fd.cFileName);
                } while (FindNextFileW(h, &fd));
                FindClose(h);
                std::sort(folders.begin(), folders.end());
                for (const auto& folder : folders)
                {
                    DlcIconSource src;
                    src.root = dlcBase + folder + L"\\";
                    std::vector<uint8_t> bytes;
                    src.manifest.valid = ReadWholeFile(src.root + L"0012\\0.pamt", bytes) &&
                                         ParseIndex(bytes, src.manifest.index);
                    if (src.manifest.valid) list.push_back(std::move(src));
                }
            }
            return list;
        }();
        for (auto& src : sources)
        {
            const auto* f = Find(src.manifest, "ui/texture/icon", fileName, true);
            if (f && f->comp <= 2 && Payload(src.root, 12, *f, out)) return true;
        }
        return false;
    }
}
