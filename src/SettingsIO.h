// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#pragma once
#include "Configuration.h"
#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace NPCFix
{
    struct SettingsIO
    {
        static std::wstring Wide(std::string_view value)
        {
            return {value.begin(), value.end()};
        }

        static std::string Trim(std::string_view s)
        {
            std::size_t start = 0;
            while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) ++start;
            std::size_t end = s.size();
            while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) --end;
            return std::string(s.substr(start, end - start));
        }

        static bool EqualIgnoreCase(std::string_view a, std::string_view b)
        {
            if (a.size() != b.size()) return false;
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
                    return false;
                }
            }
            return true;
        }

        static std::string DecodeRawText(std::string_view raw)
        {
            // Support UTF-16 LE and UTF-16 BE BOM files (e.g. edited in legacy Windows editors).
            const bool isUtf16LE = raw.size() >= 2 &&
                static_cast<unsigned char>(raw[0]) == 0xFF &&
                static_cast<unsigned char>(raw[1]) == 0xFE;
            const bool isUtf16BE = raw.size() >= 2 &&
                static_cast<unsigned char>(raw[0]) == 0xFE &&
                static_cast<unsigned char>(raw[1]) == 0xFF;
            if (isUtf16LE || isUtf16BE) {
                const std::size_t wcharCount = (raw.size() - 2) / 2;
                std::wstring wide(wcharCount, L'\0');
                for (std::size_t i = 0; i < wcharCount; ++i) {
                    const auto b0 = static_cast<unsigned char>(raw[2 + i * 2]);
                    const auto b1 = static_cast<unsigned char>(raw[2 + i * 2 + 1]);
                    wide[i] = isUtf16LE
                        ? static_cast<wchar_t>(b0 | (static_cast<unsigned>(b1) << 8))
                        : static_cast<wchar_t>((static_cast<unsigned>(b0) << 8) | b1);
                }
                if (wide.empty()) return {};
                const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
                if (needed <= 0) return {};
                std::string utf8(static_cast<std::size_t>(needed), '\0');
                WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
                return utf8;
            }
            return std::string(raw);
        }

        static std::vector<std::string> SplitLines(std::string_view content)
        {
            if (content.size() >= 3 &&
                static_cast<unsigned char>(content[0]) == 0xEF &&
                static_cast<unsigned char>(content[1]) == 0xBB &&
                static_cast<unsigned char>(content[2]) == 0xBF) {
                content.remove_prefix(3);
            }
            std::vector<std::string> lines;
            std::size_t pos = 0;
            while (pos < content.size()) {
                const auto nl = content.find('\n', pos);
                auto line = (nl == std::string_view::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
                if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
                lines.emplace_back(line);
                if (nl == std::string_view::npos) break;
                pos = nl + 1;
            }
            return lines;
        }

        static std::string ParseSectionHeader(std::string_view line)
        {
            const auto trimmed = Trim(line);
            if (trimmed.size() < 2 || trimmed.front() != '[') return {};
            const auto close = trimmed.find(']');
            if (close == std::string::npos || close <= 1) return {};
            return Trim(std::string_view(trimmed).substr(1, close - 1));
        }

        static bool ParseKeyValue(std::string_view line, std::string& outKey, std::string& outValue)
        {
            const auto trimmed = Trim(line);
            if (trimmed.empty() || trimmed.front() == ';' || trimmed.front() == '#' || trimmed.front() == '[') {
                return false;
            }
            const auto eq = trimmed.find('=');
            if (eq == std::string::npos || eq == 0) return false;
            outKey = Trim(std::string_view(trimmed).substr(0, eq));
            if (outKey.empty()) return false;
            outValue = Trim(std::string_view(trimmed).substr(eq + 1));
            return true;
        }

        static Configuration ParseContent(std::string_view content)
        {
            struct Entry { std::string section, key, value; };
            std::vector<Entry> entries;
            std::string currentSection;
            for (const auto& line : SplitLines(content)) {
                if (const auto sec = ParseSectionHeader(line); !sec.empty()) {
                    currentSection = sec;
                    continue;
                }
                std::string key, rawValue;
                if (!ParseKeyValue(line, key, rawValue)) continue;
                std::string clean;
                bool valid = true;
                for (const char ch : rawValue) {
                    if (ch == ';' || ch == '#') break;
                    if (static_cast<unsigned char>(ch) > 127) { valid = false; break; }
                    clean += ch;
                }
                clean = Trim(clean);
                if (clean.size() >= 2 &&
                    ((clean.front() == '"' && clean.back() == '"') ||
                     (clean.front() == '\'' && clean.back() == '\''))) {
                    clean = Trim(std::string_view(clean).substr(1, clean.size() - 2));
                }
                if (!valid || clean.size() >= 127) clean.clear();
                entries.push_back({currentSection, std::move(key), std::move(clean)});
            }

            // Last occurrence in a section wins (matches Skyrim INI override semantics).
            return Configuration::Parse([&](const char* section, const char* key) -> std::string {
                for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
                    if (EqualIgnoreCase(it->section, section) && EqualIgnoreCase(it->key, key)) {
                        return it->value;
                    }
                }
                return {};
            });
        }

        static std::string PatchContent(std::string_view existing, const Configuration& value)
        {
            struct KV { std::string section, key, text; bool written{}; };
            std::vector<KV> updates;
            updates.reserve(20);
            value.WriteTo([&](const char* section, const char* key, std::string_view text) {
                updates.push_back({section, key, std::string(text), false});
            });

            auto rawLines = SplitLines(existing);
            std::vector<std::string> lines;
            lines.reserve(rawLines.size() + updates.size());
            std::string currentSection;

            // Pass 1: update first occurrence of each known key in place (preserving inline comments)
            // and drop duplicate definitions of the same managed key within the same section.
            for (auto& line : rawLines) {
                if (const auto sec = ParseSectionHeader(line); !sec.empty()) {
                    currentSection = sec;
                    lines.push_back(std::move(line));
                    continue;
                }
                std::string key, oldVal;
                if (!ParseKeyValue(line, key, oldVal)) {
                    lines.push_back(std::move(line));
                    continue;
                }
                bool dropDuplicate = false;
                for (auto& upd : updates) {
                    if (EqualIgnoreCase(currentSection, upd.section) && EqualIgnoreCase(key, upd.key)) {
                        if (upd.written) {
                            dropDuplicate = true;
                        } else {
                            std::string commentSuffix;
                            const auto eqPos = line.find('=');
                            if (eqPos != std::string::npos) {
                                const auto rhs = std::string_view(line).substr(eqPos + 1);
                                const auto commentPos = rhs.find_first_of(";#");
                                if (commentPos != std::string_view::npos) {
                                    commentSuffix = " " + Trim(rhs.substr(commentPos));
                                }
                            }
                            line = upd.key + " = " + upd.text + commentSuffix;
                            upd.written = true;
                        }
                        break;
                    }
                }
                if (!dropDuplicate) {
                    lines.push_back(std::move(line));
                }
            }

            // Pass 2: insert missing keys right after the last key=value line of their existing section
            // (never below trailing comment banners that belong to the following section).
            for (auto& upd : updates) {
                if (upd.written) continue;
                std::size_t insertPos = std::string::npos;
                bool inTarget = false;
                for (std::size_t i = 0; i < lines.size(); ++i) {
                    if (const auto sec = ParseSectionHeader(lines[i]); !sec.empty()) {
                        if (inTarget) break;
                        if (EqualIgnoreCase(sec, upd.section)) {
                            inTarget = true;
                            insertPos = i + 1;
                        }
                    } else if (inTarget) {
                        std::string k, v;
                        if (ParseKeyValue(lines[i], k, v)) {
                            insertPos = i + 1;
                        }
                    }
                }
                if (inTarget && insertPos != std::string::npos) {
                    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insertPos), upd.key + " = " + upd.text);
                    upd.written = true;
                }
            }

            // Pass 3: append any still-missing sections at the end.
            for (std::size_t i = 0; i < updates.size(); ++i) {
                if (updates[i].written) continue;
                const std::string targetSec = updates[i].section;
                if (!lines.empty() && !Trim(lines.back()).empty()) {
                    lines.emplace_back();
                }
                lines.push_back("[" + targetSec + "]");
                for (std::size_t j = i; j < updates.size(); ++j) {
                    if (!updates[j].written && EqualIgnoreCase(updates[j].section, targetSec)) {
                        lines.push_back(updates[j].key + " = " + updates[j].text);
                        updates[j].written = true;
                    }
                }
            }

            std::string out;
            out.reserve(existing.size() + 512);
            for (const auto& line : lines) {
                out += line;
                out += "\r\n";
            }
            return out;
        }

        static bool ReadWholeFile(const std::filesystem::path& path, std::string& out, bool* outIsHardlink = nullptr, std::string* outRawBytes = nullptr)
        {
            out.clear();
            if (outIsHardlink) *outIsHardlink = false;
            if (outRawBytes) outRawBytes->clear();
            const auto file = CreateFileW(
                path.c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) return false;

            if (outIsHardlink) {
                BY_HANDLE_FILE_INFORMATION info{};
                if (GetFileInformationByHandle(file, &info) && info.nNumberOfLinks > 1) {
                    *outIsHardlink = true;
                }
            }

            LARGE_INTEGER size{};
            if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > 1024 * 1024) {
                CloseHandle(file);
                return false;
            }
            std::string raw(static_cast<std::size_t>(size.QuadPart), '\0');
            std::size_t totalRead = 0;
            while (totalRead < raw.size()) {
                DWORD chunk = 0;
                const auto remaining = static_cast<DWORD>(raw.size() - totalRead);
                if (!ReadFile(file, raw.data() + totalRead, remaining, &chunk, nullptr)) {
                    CloseHandle(file);
                    return false;
                }
                if (chunk == 0) break;
                totalRead += chunk;
            }
            raw.resize(totalRead);
            CloseHandle(file);
            out = DecodeRawText(raw);
            if (outRawBytes) *outRawBytes = std::move(raw);
            return true;
        }

        static bool WriteAllBytes(HANDLE handle, std::string_view data)
        {
            std::size_t writtenTotal = 0;
            while (writtenTotal < data.size()) {
                DWORD chunk = 0;
                const auto remaining = static_cast<DWORD>(data.size() - writtenTotal);
                if (!WriteFile(handle, data.data() + writtenTotal, remaining, &chunk, nullptr) || chunk == 0) {
                    return false;
                }
                writtenTotal += chunk;
            }
            return true;
        }

        static bool Load(const std::filesystem::path& path, Configuration& result)
        {
            const auto attributes = GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
            std::string content;
            if (!ReadWholeFile(path, content)) return false;
            result = ParseContent(content);
            return true;
        }

        static bool Save(const std::filesystem::path& path, const Configuration& value)
        {
            const auto attributes = GetFileAttributesW(path.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY))) {
                return false;
            }
            if (attributes == INVALID_FILE_ATTRIBUTES && path.has_parent_path()) {
                std::error_code ec;
                std::filesystem::create_directories(path.parent_path(), ec);
            }
            std::string existing;
            std::string rawExisting;
            bool isHardlink = false;
            if (attributes != INVALID_FILE_ATTRIBUTES) {
                if (!ReadWholeFile(path, existing, &isHardlink, &rawExisting)) return false;
            }

            const std::string output = PatchContent(existing, value);
            if (attributes != INVALID_FILE_ATTRIBUTES && rawExisting == output) {
                return true;
            }

            // Preserve NTFS hardlinks (e.g. Vortex deployment) by updating in place instead of replacing the inode.
            // Never silently fall through to MoveFileExW on failure, which would sever the hardlink.
            if (isHardlink) {
                const auto handle = CreateFileW(
                    path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (handle == INVALID_HANDLE_VALUE) return false;
                const bool ok = WriteAllBytes(handle, output) && SetEndOfFile(handle) != FALSE;
                CloseHandle(handle);
                return ok;
            }

            static std::atomic<std::uint64_t> tempSeq{0};
            auto temporary = path;
            temporary += L".npcfix." + std::to_wstring(GetCurrentProcessId()) + L"."
                + std::to_wstring(GetTickCount64()) + L"." + std::to_wstring(tempSeq.fetch_add(1, std::memory_order_relaxed)) + L".tmp";
            const auto handle = CreateFileW(
                temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE) return false;

            bool ok = WriteAllBytes(handle, output);
            CloseHandle(handle);

            if (ok) {
                ok = MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
            }
            if (!ok) {
                DeleteFileW(temporary.c_str());
            }
            return ok;
        }
    };
}
