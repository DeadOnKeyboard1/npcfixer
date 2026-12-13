// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#include "PCH.h"
#include "VisibilityFixer.h"
#include "Settings.h"
#include "Menu.h"
#include <spdlog/sinks/null_sink.h>
#include <array>

void InitializeLog() {
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("NPCFixer", std::make_shared<spdlog::sinks::null_sink_mt>()));
    try {
        auto path = logger::log_directory();
        if (!path) return;
        std::filesystem::create_directories(*path);
        *path /= "NPCFixer.log"sv;
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);

        auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));

        log->set_level(spdlog::level::info);
        log->flush_on(spdlog::level::warn);

        spdlog::set_default_logger(std::move(log));
        spdlog::set_pattern("[%H:%M:%S] %v"s);
    } catch (const spdlog::spdlog_ex&) {
        OutputDebugStringA("NPC Fixer: file logging is unavailable.\n");
    } catch (const std::filesystem::filesystem_error&) {
        OutputDebugStringA("NPC Fixer: log directory is unavailable.\n");
    }
}

SKSEPluginInfo(
    .Version = { 1, 4, 11, 0 },
    .Name = "NPCFixer",
    .Author = "arifkulpu",
    .StructCompatibility = SKSE::StructCompatibility::Dependent,
    .RuntimeCompatibility = { SKSE::VersionIndependence::AddressLibrary, true }
);

namespace Console {
    bool FixNpcs(const RE::SCRIPT_PARAMETER*, RE::SCRIPT_FUNCTION::ScriptData*, RE::TESObjectREFR*, RE::TESObjectREFR*, RE::Script*, RE::ScriptLocals*, double& result, std::uint32_t&) {
        const bool requested = VisibilityFixer::ProcessFixes(true);
        if (auto console = RE::ConsoleLog::GetSingleton()) {
            console->Print(requested ? "NPC Fixer: scan requested, including the selected NPC. Close the console; skip reasons are written to NPCFixer.log." :
                "NPC Fixer: scan unavailable until a game has finished loading.");
        }
        result = requested ? 1.0 : 0.0;
        return true;
    }

    void Register() {
        auto commands = RE::SCRIPT_FUNCTION::GetFirstConsoleCommand();
        if (!commands) {
            logger::error("Console command table not found!");
            return;
        }

        constexpr std::array<std::string_view, 4> kCandidateSlots{
            "ToggleNavMesh", "TogglePathLine", "ToggleOcclusion", "ToggleBounds"
        };
        for (const auto targetSlot : kCandidateSlots) {
            for (std::uint32_t i = 0; i < RE::SCRIPT_FUNCTION::Commands::kConsoleCommandsEnd; ++i) {
                auto& command = commands[i];
                if (!command.functionName || std::string_view(command.functionName) != targetSlot) continue;
                if (command.conditionFunction != nullptr || command.numParams != 0) continue;

                static constexpr char kName[] = "fixnpcs";
                static constexpr char kShortName[] = "fnp";
                static constexpr char kHelp[] = "Force-scan and repair nearby naked or invisible NPCs.";

                REL::safe_write(reinterpret_cast<std::uintptr_t>(&command.functionName), reinterpret_cast<std::uintptr_t>(kName));
                REL::safe_write(reinterpret_cast<std::uintptr_t>(&command.shortName), reinterpret_cast<std::uintptr_t>(kShortName));
                REL::safe_write(reinterpret_cast<std::uintptr_t>(&command.helpString), reinterpret_cast<std::uintptr_t>(kHelp));
                REL::safe_write(reinterpret_cast<std::uintptr_t>(&command.executeFunction), reinterpret_cast<std::uintptr_t>(FixNpcs));

                REL::safe_write(reinterpret_cast<std::uintptr_t>(&command.numParams), static_cast<std::uint16_t>(0));
                REL::safe_write(reinterpret_cast<std::uintptr_t>(&command.params), reinterpret_cast<std::uintptr_t>(nullptr));
                REL::safe_write(reinterpret_cast<std::uintptr_t>(&command.referenceFunction), false);

                logger::info("Console command 'fixnpcs' ('fnp') registered on {}.", targetSlot);
                return;
            }
        }
        logger::warn("Console command 'fixnpcs' could not be registered (all candidate debug slots already in use).");
    }
}

void OnMessage(SKSE::MessagingInterface::Message* a_msg) {
    static bool ready{};
    if (!a_msg) return;
    if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
        if (!ready && VisibilityFixer::Install()) {
            Console::Register();
            NPCFixMenu::Register();
            ready = true;
        }
        return;
    }
    if (!ready) return;
    switch (a_msg->type) {
    case SKSE::MessagingInterface::kPreLoadGame:
        VisibilityFixer::SetGameActive(false);
        break;
    case SKSE::MessagingInterface::kNewGame:
        VisibilityFixer::ClearFixedActors();
        VisibilityFixer::SetGameActive(true);
        break;
    case SKSE::MessagingInterface::kPostLoadGame:
        VisibilityFixer::SetGameActive(a_msg->data != nullptr);
        break;
    }
}

SKSEPluginLoad(SKSE::LoadInterface* a_skse) {
    // Prevent CommonLibSSE-NG from opening a duplicate default log file before InitializeLog().
    if constexpr (requires { SKSE::Init(a_skse, false); }) {
        SKSE::Init(a_skse, false);
    } else {
        SKSE::Init(a_skse);
    }
    InitializeLog();

    Settings::GetSingleton().Load();

    auto ver = a_skse->RuntimeVersion();
    logger::info("NPC Fixer v1.4.11 loading (Runtime: {})", ver.string());

    auto messaging = SKSE::GetMessagingInterface();
    if (!messaging || !messaging->RegisterListener(OnMessage)) {
        logger::error("Failed to register SKSE messaging listener!");
        return false;
    }

    logger::info("NPC Fixer loaded successfully.");
    if (auto log = spdlog::default_logger()) log->flush();

    return true;
}
