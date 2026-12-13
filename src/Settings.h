// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#pragma once
#include "PCH.h"
#include "Configuration.h"
#include "SettingsIO.h"

class Settings
{
public:
    static Settings& GetSingleton() { static Settings value; return value; }
    NPCFix::Configuration Capture() const { return store.Capture(); }
    void Apply(NPCFix::Configuration value) { store.Publish(value); }
    bool Load()
    {
        std::scoped_lock lock(ioMutex);
        NPCFix::Configuration value;
        if (!NPCFix::SettingsIO::Load(Path(), value)) return false;
        store.Publish(value);
        logger::info("NPC Fixer: INI settings loaded");
        return true;
    }
    bool Save()
    {
        std::scoped_lock lock(ioMutex);
        const bool saved = NPCFix::SettingsIO::Save(Path(), Capture());
        if (saved) logger::info("NPC Fixer: INI settings saved");
        else logger::warn("NPC Fixer: INI save failed; live settings remain active");
        return saved;
    }
private:
    static const std::filesystem::path& Path()
    {
        static const auto path = std::filesystem::path(REL::Module::get().filePath()).parent_path() / L"Data/SKSE/Plugins/NakedNPCFix.ini";
        return path;
    }
    NPCFix::ConfigurationStore store;
    std::mutex ioMutex;
};
