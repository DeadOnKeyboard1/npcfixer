// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#include "PCH.h"
#include "Menu.h"
#include "Settings.h"
#include "VisibilityFixer.h"
#include <SKSEMenuFramework.h>
#include <chrono>
namespace ImGui = ImGuiMCP;

namespace NPCFixMenu
{
    namespace
    {
        struct Notice
        {
            std::string text;
            std::chrono::steady_clock::time_point expires{};

            void Set(const char* message)
            {
                text = message;
                expires = std::chrono::steady_clock::now() + std::chrono::seconds(6);
            }
            void Render()
            {
                if (std::chrono::steady_clock::now() >= expires) text.clear();
                if (!text.empty()) ImGui::TextWrapped("%s", text.c_str());
            }
        };
        Notice settingsNotice;
        Notice scanNotice;
        bool hasUnsavedChanges{};
        void __stdcall RenderSettings()
        {
            auto value = Settings::GetSingleton().Capture();
            bool changed{};
            ImGui::TextWrapped(hasUnsavedChanges
                ? "NPC Fixer v1.4.11 - [Unsaved live changes] Click Save INI to keep them after restarting Skyrim."
                : "NPC Fixer v1.4.11 - changes apply live. Use Save INI to keep them after restarting Skyrim.");
            ImGui::SeparatorText("Repair options");
            changed |= ImGui::Checkbox("Repair missing torso clothing", &value.fixNakedness);
            changed |= ImGui::Checkbox("Also restore missing hands and feet (gloves/boots)", &value.fixHandsAndFeet);
            changed |= ImGui::Checkbox("Respect & restore modular 2-piece outfits (TAWOBA/TEWOBA/bikini slots 46/49/52/56)", &value.respectModularOutfits);
            changed |= ImGui::Checkbox("Use deep 3D reset (DoReset3D) on persistent/desynced faults", &value.useDeep3DReset);
            bool includeFollowers = !value.ignoreFollowers;
            if (ImGui::Checkbox("Include followers and commanded actors", &includeFollowers)) {
                value.ignoreFollowers = !includeFollowers; changed = true;
            }
            changed |= ImGui::Checkbox("Repair missing corpse models", &value.fixCorpseModels);
            changed |= ImGui::Checkbox("Restore torso clothing on corpses", &value.dressCorpses);
            ImGui::TextWrapped("Corpse clothing requires clothing repair above. It may restore an outfit item already looted. Corpses are never resurrected; ash piles and missing heads are untouched.");
            ImGui::SeparatorText("Timing and frame budgets");
            changed |= ImGui::InputDouble("Scan interval (seconds, 1-3600)", &value.scanInterval, 1, 5, "%.3f");
            changed |= ImGui::InputDouble("Repair cooldown (seconds, 0-86400)", &value.cooldown, 1, 10, "%.3f");
            changed |= ImGui::InputDouble("Delay after loading (seconds, 0-300)", &value.startupDelay, 1, 5, "%.3f");
            changed |= ImGui::InputInt("Repairs per frame (1-16)", &value.maxFixesPerFrame);
            changed |= ImGui::InputInt("Actor checks per frame (1-64)", &value.maxScansPerFrame);
            ImGui::SeparatorText("Compatibility");
            changed |= ImGui::Checkbox("Protect Bathing in Skyrim actors", &value.protectBathingActors);
            changed |= ImGui::InputDouble("Post-bath protection (seconds, 0-300)", &value.bathingGrace, 1, 5, "%.3f");
            changed |= ImGui::Checkbox("Protect Devious Devices restraints & bondage", &value.protectDeviousDevices);
            ImGui::TextWrapped("Active OStim and SexLab scenes remain protected. Combat, dialogue, killmoves, ragdolls and unavailable references are deferred. Quest status alone does not exclude an NPC.");
            ImGui::SeparatorText("Diagnostics");
            changed |= ImGui::Checkbox("Log repair requests", &value.logFixes);
            changed |= ImGui::Checkbox("Verbose queue/cancellation logging", &value.verboseLogging);
            if (changed) {
                Settings::GetSingleton().Apply(value);
                hasUnsavedChanges = true;
                settingsNotice.Set("Live settings updated; not yet saved to INI.");
            }
            if (ImGui::Button("Save INI")) {
                const bool saved = Settings::GetSingleton().Save();
                if (saved) hasUnsavedChanges = false;
                settingsNotice.Set(saved ? "Settings saved to NakedNPCFix.ini." : "Save failed. Live settings remain active; check file permissions.");
            }
            ImGui::SameLine();
            if (ImGui::Button("Reload INI")) {
                const bool loaded = Settings::GetSingleton().Load();
                if (loaded) hasUnsavedChanges = false;
                settingsNotice.Set(loaded ? "INI settings reloaded and applied live." : "INI could not be read; current settings kept.");
            }
            ImGui::SameLine();
            if (ImGui::Button("Restore defaults")) {
                Settings::GetSingleton().Apply({});
                hasUnsavedChanges = true;
                settingsNotice.Set("Default settings applied live; use Save INI to keep them.");
            }
            settingsNotice.Render();
        }
        void __stdcall RenderStatus()
        {
            const auto state = VisibilityFixer::GetIntegrationStatus();
            ImGui::SeparatorText("Optional mod detection");
            if (!state.dataReady) ImGui::TextWrapped("Waiting for game data to finish loading.");
            const auto status = [](const char* name, bool loaded, bool ready) {
                ImGui::TextWrapped("%s: %s | protection interface: %s", name, loaded ? "detected" : "not detected", ready ? "available" : "unavailable");
            };
            status("OStim", state.ostimLoaded, state.ostimGuardReady);
            status("SexLab", state.sexlabLoaded, state.sexlabGuardReady);
            status("Bathing in Skyrim Renewed", state.bathingLoaded, state.bathingGuardReady);
            const auto config = Settings::GetSingleton().Capture();
            ImGui::TextWrapped("Bathing protection: %s | Devious Devices protection: %s",
                config.protectBathingActors ? "enabled" : "disabled",
                config.protectDeviousDevices ? "enabled" : "disabled");
            ImGui::TextWrapped("These are loaded-plugin and form-interface checks. They do not claim that a scene is currently running.");
            ImGui::SeparatorText("Manual repair scan");
            if (ImGui::Button("Scan nearby NPCs now")) scanNotice.Set(VisibilityFixer::RequestScanFromMenu() ?
                "Scan queued. Close the menu to run repairs; actor/scene protections remain active." : "Load a game before requesting a scan.");
            ImGui::TextWrapped("Manual scans bypass the cooldown. For a specific console-selected NPC, use fixnpcs or fnp. Inspection and exclusion reasons are written to NPCFixer.log.");
            scanNotice.Render();
        }
    }
    void Register()
    {
        static bool registered{};
        if (registered) return;
        const auto module = GetMenuFrameworkModule();
        if (!module) { logger::info("Optional SKSE Menu Framework not loaded; INI and console controls remain available"); return; }
        for (const auto name : {"GetMenuFrameworkVersion", "AddSectionItem", "igTextWrappedV", "igSeparatorText", "igCheckbox",
                                "igInputDouble", "igInputInt", "igButton", "igSameLine"}) {
            if (!GetProcAddress(module, name)) { logger::warn("NPC Fixer menu unavailable: framework export {} missing", name); return; }
        }
        const auto getVersion = GetMenuFrameworkFunction<float (*)()>("GetMenuFrameworkVersion");
        const auto version = getVersion();
        if (!std::isfinite(version) || version < 3 || version >= 4) {
            logger::warn("NPC Fixer menu requires the reviewed SKSE Menu Framework 3 API; detected {}", version); return;
        }
        SKSEMenuFramework::SetSection("NPC Fixer");
        SKSEMenuFramework::AddSectionItem("Settings", RenderSettings);
        SKSEMenuFramework::AddSectionItem("Status and tools", RenderStatus);
        registered = true;
        logger::info("NPC Fixer SKSE Menu Framework pages registered");
    }
}
