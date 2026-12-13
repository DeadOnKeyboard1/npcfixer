// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#pragma once
#include "FixPolicy.h"
#include <mutex>
#include <string>

namespace NPCFix
{
    struct Configuration
    {
        double scanInterval{5}, cooldown{60}, startupDelay{10}, bathingGrace{20};
        int maxFixesPerFrame{2}, maxScansPerFrame{8};
        bool fixNakedness{true}, fixHandsAndFeet{true}, useDeep3DReset{true};
        bool respectModularOutfits{true}, protectDeviousDevices{true};
        bool ignoreFollowers{false}, protectBathingActors{true};
        bool fixCorpseModels{true}, dressCorpses{false};
        bool logFixes{true}, verboseLogging{false};

        bool AllowClothing(bool dead) const { return fixNakedness && (!dead || dressCorpses); }
        bool AllowHandsAndFeet(bool dead) const { return AllowClothing(dead) && fixHandsAndFeet; }
        bool AllowModels(bool dead) const { return !dead || fixCorpseModels; }

        Configuration Normalized() const
        {
            auto value = *this;
            const auto finite = [](double v, double fallback, double lo, double hi) {
                return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback;
            };
            value.scanInterval = finite(scanInterval, 5, 1, 3600);
            value.cooldown = finite(cooldown, 60, 0, 86400);
            value.startupDelay = finite(startupDelay, 10, 0, 300);
            value.bathingGrace = finite(bathingGrace, 20, 0, 300);
            value.maxFixesPerFrame = std::clamp(maxFixesPerFrame, 1, 16);
            value.maxScansPerFrame = std::clamp(maxScansPerFrame, 1, 64);
            return value;
        }
        template<class Read> static Configuration Parse(Read read)
        {
            Configuration value;
            value.scanInterval = FixPolicy::Number(read("General", "fScanInterval"), 5, 1, 3600);
            value.cooldown = FixPolicy::Number(read("General", "fCooldown"), 60, 0, 86400);
            value.startupDelay = FixPolicy::Number(read("General", "fStartupDelay"), 10, 0, 300);
            value.maxFixesPerFrame = static_cast<int>(FixPolicy::Number(read("General", "iMaxFixesPerFrame"), 2, 1, 16));
            value.maxScansPerFrame = static_cast<int>(FixPolicy::Number(read("General", "iMaxScansPerFrame"), 8, 1, 64));
            value.fixNakedness = FixPolicy::Flag(read("General", "bFixNakedness"), true);
            value.fixHandsAndFeet = FixPolicy::Flag(read("General", "bFixHandsAndFeet"), true);
            value.useDeep3DReset = FixPolicy::Flag(read("General", "bUseDeep3DReset"), true);
            value.respectModularOutfits = FixPolicy::Flag(read("General", "bRespectModularOutfits"), true);
            value.ignoreFollowers = FixPolicy::Flag(read("General", "bIgnoreFollowers"), false);
            value.fixCorpseModels = FixPolicy::Flag(read("General", "bFixCorpseModels"), true);
            value.dressCorpses = FixPolicy::Flag(read("General", "bDressCorpses"), false);
            value.protectBathingActors = FixPolicy::Flag(read("Compatibility", "bProtectBathingActors"), true);
            value.bathingGrace = FixPolicy::Number(read("Compatibility", "fBathingGrace"), 20, 0, 300);
            value.protectDeviousDevices = FixPolicy::Flag(read("Compatibility", "bProtectDeviousDevices"), true);
            value.logFixes = FixPolicy::Flag(read("Debug", "bLogFixes"), true);
            value.verboseLogging = FixPolicy::Flag(read("Debug", "bVerboseLogging"), false);
            return value;
        }
        template<class Write> void WriteTo(Write write) const
        {
            const auto value = Normalized();
            const auto number = [&](const char* section, const char* key, double number) {
                char buffer[64]{};
                const auto result = std::to_chars(buffer, buffer + sizeof(buffer), number, std::chars_format::general, 17);
                write(section, key, std::string(buffer, result.ptr));
            };
            const auto flag = [&](const char* section, const char* key, bool enabled) { write(section, key, enabled ? "1" : "0"); };
            number("General", "fScanInterval", value.scanInterval);
            number("General", "fCooldown", value.cooldown);
            number("General", "fStartupDelay", value.startupDelay);
            number("General", "iMaxFixesPerFrame", value.maxFixesPerFrame);
            number("General", "iMaxScansPerFrame", value.maxScansPerFrame);
            flag("General", "bFixNakedness", value.fixNakedness);
            flag("General", "bFixHandsAndFeet", value.fixHandsAndFeet);
            flag("General", "bUseDeep3DReset", value.useDeep3DReset);
            flag("General", "bRespectModularOutfits", value.respectModularOutfits);
            flag("General", "bIgnoreFollowers", value.ignoreFollowers);
            flag("General", "bFixCorpseModels", value.fixCorpseModels);
            flag("General", "bDressCorpses", value.dressCorpses);
            flag("Compatibility", "bProtectBathingActors", value.protectBathingActors);
            number("Compatibility", "fBathingGrace", value.bathingGrace);
            flag("Compatibility", "bProtectDeviousDevices", value.protectDeviousDevices);
            flag("Debug", "bLogFixes", value.logFixes);
            flag("Debug", "bVerboseLogging", value.verboseLogging);
        }
    };
    class ConfigurationStore
    {
    public:
        Configuration Capture() const { std::scoped_lock lock(mutex); return value; }
        void Publish(Configuration next) { next = next.Normalized(); std::scoped_lock lock(mutex); value = next; }
    private:
        mutable std::mutex mutex;
        Configuration value;
    };
}
