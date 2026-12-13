// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#pragma once
#include "Configuration.h"
#include <Windows.h>
#include <filesystem>

namespace NPCFix
{
    struct SettingsIO
    {
        static std::wstring Wide(std::string_view value) { return {value.begin(), value.end()}; }
        static bool Load(const std::filesystem::path& path, Configuration& result)
        {
            const auto attributes = GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
            const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) return false;
            CloseHandle(file);
            WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());
            result = Configuration::Parse([&](const char* section, const char* key) {
                wchar_t buffer[128]{};
                const auto copied = GetPrivateProfileStringW(Wide(section).c_str(), Wide(key).c_str(), L"", buffer, 128, path.c_str());
                if (copied >= 127) return std::string{};
                std::string text;
                for (const auto ch : buffer) {
                    if (!ch) break;
                    if (ch == L';' || ch == L'#') break;
                    if (ch > 127) return std::string{};
                    text += static_cast<char>(ch);
                }
                return text;
            });
            return true;
        }
        static bool Save(const std::filesystem::path& path, const Configuration& value)
        {
            const auto attributes = GetFileAttributesW(path.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY))) return false;
            auto temporary = path;
            temporary += L".npcfix." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64()) + L".tmp";
            const auto reserved = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (reserved == INVALID_HANDLE_VALUE) return false;
            CloseHandle(reserved);
            bool ok = attributes == INVALID_FILE_ATTRIBUTES || CopyFileW(path.c_str(), temporary.c_str(), FALSE);
            if (ok) value.WriteTo([&](const char* section, const char* key, std::string_view text) {
                if (ok) ok = WritePrivateProfileStringW(Wide(section).c_str(), Wide(key).c_str(), Wide(text).c_str(), temporary.c_str()) != FALSE;
            });
            WritePrivateProfileStringW(nullptr, nullptr, nullptr, temporary.c_str());
            if (ok) ok = MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
            if (!ok) DeleteFileW(temporary.c_str());
            return ok;
        }
    };
}
