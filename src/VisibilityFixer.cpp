// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#include "PCH.h"
#include "VisibilityFixer.h"
#include "Settings.h"
#include "FixPolicy.h"
#include "ActorAccess.h"
#include "MainUpdateChain.h"
#include <Windows.h>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace VisibilityFixer
{
    namespace
    {
        using Slot = RE::BIPED_MODEL::BipedObjectSlot;

        // Modular clothing slots (e.g. TAWOBA / TEWOBA / Stormcloak Bikini tops & bottoms) using exact CK slot bits (slot - 30).
        constexpr Slot kModChestPrimarySlot = static_cast<Slot>(1u << 16);   // Slot 46
        constexpr Slot kModPelvisPrimarySlot = static_cast<Slot>(1u << 19);  // Slot 49
        constexpr Slot kModPelvisSecondarySlot = static_cast<Slot>(1u << 22);// Slot 52
        constexpr Slot kModChestSecondarySlot = static_cast<Slot>(1u << 26); // Slot 56
        constexpr std::size_t kModChestPrimaryIndex = 16;   // Slot 46
        constexpr std::size_t kModPelvisPrimaryIndex = 19;  // Slot 49
        constexpr std::size_t kModPelvisSecondaryIndex = 22;// Slot 52
        constexpr std::size_t kModChestSecondaryIndex = 26; // Slot 56

        double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
        constexpr double kFrameBudgetSeconds = 0.002;
        constexpr double kSlowWorkSeconds = 0.025;
        constexpr double kDeepResetMinSpacingSeconds = 0.25;
        constexpr double kLoadedSettleSeconds = 1.5;
        constexpr float kMinValidNodeScale = 0.001f;
        constexpr float kZeroAlphaThreshold = 0.05f;
        constexpr float kAlphaCheckMaxDistSq = 3000.0f * 3000.0f;
        constexpr float kMissing3DLivingMaxDistSq = 4500.0f * 4500.0f;
        constexpr float kMissing3DDeadMaxDistSq = 2500.0f * 2500.0f;
        constexpr RE::FormID kPlayerRefFormID = 0x14;
        constexpr std::size_t kMaxInboxEntries = 4096;
        constexpr std::size_t kMaxLoadedInboxEntries = 8192;
        constexpr std::size_t kMaxLoadedDrainedPerFrame = 96;
        // RefreshReason bits populated directly by ProbeActorState() (used for fast backoff comparisons).
        constexpr std::uint32_t kProbeRefreshMask =
            FixPolicy::RefreshReason::MissingBodyClone |
            FixPolicy::RefreshReason::MissingPartClone |
            FixPolicy::RefreshReason::CulledNode |
            FixPolicy::RefreshReason::DetachedOrZeroScale |
            FixPolicy::RefreshReason::ZeroAlpha |
            FixPolicy::RefreshReason::MissingBiped;

        struct CheckedBipedSlot
        {
            RE::BIPED_OBJECTS::BIPED_OBJECT objectIndex;
            Slot armorSlot;
            std::uint8_t bit;
            bool isBody;
            bool isSecondarySlot;
            const char* label;
        };

        // Never check kHead / kHair for partClone presence: uncovered NPCs store BGSHeadPart*
        // there with part!=nullptr and partClone==nullptr because FaceGen merges them into
        // BSFaceGenNiNodeSkinned (which is checked separately via GetFaceNodeSkinned()).
        constexpr std::array<CheckedBipedSlot, 5> kCheckedBipedSlots{{
            {RE::BIPED_OBJECTS::kBody,     Slot::kBody,     1u << 0, true,  false, "body"    },
            {RE::BIPED_OBJECTS::kHands,    Slot::kHands,    1u << 1, false, false, "hands"   },
            {RE::BIPED_OBJECTS::kForearms, Slot::kForearms, 1u << 2, false, true,  "forearms"},
            {RE::BIPED_OBJECTS::kFeet,     Slot::kFeet,     1u << 3, false, false, "feet"    },
            {RE::BIPED_OBJECTS::kCalves,   Slot::kCalves,   1u << 4, false, true,  "calves"  }
        }};

        std::string DescribeBrokenPartMask(std::uint8_t mask)
        {
            if (mask == 0) return "none";
            std::string out;
            for (const auto& slot : kCheckedBipedSlots) {
                if ((mask & slot.bit) == 0) continue;
                if (!out.empty()) out += '+';
                out += slot.label;
            }
            return out.empty() ? "none" : out;
        }

        struct CleanInventorySignature
        {
            bool dead{};
            bool sleeping{};
            bool hasRoot{};
            bool missingFace{};
            bool hasBodyArmor{};
            bool hasBodyClone{};
            bool hasHandsClone{};
            bool hasFeetClone{};
            bool hasValidChestClone{};
            bool hasValidPelvisClone{};
            std::uint32_t bodyItemForm{};
            std::uint32_t handsItemForm{};
            std::uint32_t feetItemForm{};
            std::uint32_t chestPrimaryForm{};
            std::uint32_t chestSecondaryForm{};
            std::uint32_t pelvisPrimaryForm{};
            std::uint32_t pelvisSecondaryForm{};
            std::uint32_t refreshMask{};
            std::uint8_t brokenPartMask{};

            bool operator==(const CleanInventorySignature&) const = default;
        };

        struct CleanInventoryEntry
        {
            CleanInventorySignature signature{};
            double verifiedAt{};
        };

        struct ResolvedOutfitChoice
        {
            RE::TESObjectARMO* armor{};
            bool guaranteed{true};
        };

        struct ArmorInventoryItem
        {
            RE::TESObjectARMO* armor{};
            std::int32_t count{};
            std::int32_t blockedCount{};
            bool worn{};
            bool wornLocked{};

            bool HasEquipableInstance() const { return count > 0 && blockedCount < count; }
        };

        // Thread-safe inbox: event sinks on background/streaming threads copy only raw IDs and
        // short strings here without ever calling TESForm::LookupByID or touching game objects.
        struct EventInbox
        {
            struct LoadedEvent { FixPolicy::Session::Token epoch; RE::FormID formID; double readyAt{}; };
            struct ContainerEvent { FixPolicy::Session::Token epoch; RE::FormID oldID; RE::FormID newID; RE::FormID baseObj; };
            struct EquipEvent { FixPolicy::Session::Token epoch; RE::FormID actorID; RE::FormID baseObj; bool equipped; };
            struct SceneEvent { FixPolicy::Session::Token epoch; std::string name; std::string arg; float number; };

            std::mutex mutex;
            std::vector<LoadedEvent> loaded;
            std::vector<ContainerEvent> container;
            std::vector<EquipEvent> equip;
            std::vector<SceneEvent> scene;

            void PushLoaded(FixPolicy::Session::Token epoch, RE::FormID id)
            {
                std::scoped_lock lock(mutex);
                if (loaded.size() < kMaxLoadedInboxEntries) loaded.push_back({epoch, id, 0.0});
            }
            void PushContainer(FixPolicy::Session::Token epoch, RE::FormID oldID, RE::FormID newID, RE::FormID baseObj)
            {
                std::scoped_lock lock(mutex);
                if (container.size() < kMaxInboxEntries) container.push_back({epoch, oldID, newID, baseObj});
            }
            void PushEquip(FixPolicy::Session::Token epoch, RE::FormID actorID, RE::FormID baseObj, bool equipped)
            {
                std::scoped_lock lock(mutex);
                if (equip.size() < kMaxInboxEntries) equip.push_back({epoch, actorID, baseObj, equipped});
            }
            void PushScene(FixPolicy::Session::Token epoch, std::string name, std::string arg, float number)
            {
                std::scoped_lock lock(mutex);
                if (scene.size() < kMaxInboxEntries) scene.push_back({epoch, std::move(name), std::move(arg), number});
            }
            void ClearLoaded()
            {
                std::scoped_lock lock(mutex);
                loaded.clear();
            }
            void Clear()
            {
                std::scoped_lock lock(mutex);
                loaded.clear();
                container.clear();
                equip.clear();
                scene.clear();
            }
        };

        // All game objects, scene state and queues are used strictly on the main thread.
        FixPolicy::Session session;
        std::uint64_t currentGeneration{};
        std::uint64_t appliedConfigRevision{};
        double startedAt{}, readyAt{}, nextScan{}, nextPrune{}, nextDeepResetAllowed{};
        bool wasInLoadingMenu{};
        NPCFix::Configuration config;
        std::atomic<unsigned> integrationFlags{};
        std::atomic<bool> acceptLoadEvents{false};
        EventInbox inbox;
        struct SettlingLoadedActor
        {
            std::uint32_t key{};
            RE::ActorHandle handle{};
            double readyAt{};
        };
        std::deque<EventInbox::LoadedEvent> pendingLoadedRaw;
        std::deque<SettlingLoadedActor> pendingLoadedActors;
        std::deque<EventInbox::ContainerEvent> pendingContainerEvents;
        std::deque<EventInbox::EquipEvent> pendingEquipEvents;
        FixPolicy::Queue<RE::ActorHandle> queue;
        FixPolicy::Requests<RE::ActorHandle> checks;
        FixPolicy::RepairTracker<RE::ActorHandle> repairs;
        FixPolicy::IncrementalDiscovery<RE::ActorHandle> discovery;
        FixPolicy::Scenes scenes;
        FixPolicy::ActorGuards actorGuards;
        FixPolicy::BathingGuards bathingGuards;
        constexpr std::uint8_t kOutfitHasModChest = 1u << 0;
        constexpr std::uint8_t kOutfitHasModPelvis = 1u << 1;
        constexpr std::uint8_t kOutfitHasHands = 1u << 2;
        constexpr std::uint8_t kOutfitHasFeet = 1u << 3;
        std::unordered_map<std::uint32_t, CleanInventoryEntry> cleanInventoryCache;
        std::unordered_map<RE::FormID, std::uint8_t> outfitSlotMaskCache;
        std::array<RE::TESFaction*, 2> followerFactions{};
        std::array<RE::TESRace*, 3> excludedSpecialRaces{};
        RE::TESFaction* ostimFaction{};
        RE::TESFaction* sexlabFaction{};
        RE::SpellItem* bathingSpell{};
        std::array<RE::EffectSetting*, 2> bathingEffects{};

        struct CachedKeywords
        {
            bool resolved{};
            std::array<RE::BGSKeyword*, 16> nonHumanoidRaces{};
            std::size_t nonHumanoidCount{};
            RE::BGSKeyword* actorTypeNPC{};
            RE::BGSKeyword* actorTypeHumanoid{};
            RE::BGSKeyword* actorTypeUndead{};
            RE::BGSKeyword* actorTypeDaedra{};
            std::array<RE::BGSKeyword*, 32> ddAny{};
            std::size_t ddAnyCount{};
            std::array<RE::BGSKeyword*, 16> ddHeavyBondage{};
            std::size_t ddHeavyBondageCount{};
            std::array<RE::BGSKeyword*, 16> ddPelvis{};
            std::size_t ddPelvisCount{};
            std::array<RE::BGSKeyword*, 16> ddChest{};
            std::size_t ddChestCount{};
        };
        CachedKeywords cachedKeywords{};

        template <class FormT, std::size_t N>
        bool HasAnyCachedKeyword(FormT* form, const std::array<RE::BGSKeyword*, N>& list, std::size_t count)
        {
            if (!form || count == 0) return false;
            for (std::size_t i = 0; i < count; ++i) {
                if (auto* kw = list[i]) {
                    if constexpr (requires { form->HasKeyword(kw); }) {
                        if (form->HasKeyword(kw)) return true;
                    }
                }
            }
            return false;
        }
        template <class FormT>
        bool HasSingleCachedKeyword(FormT* form, RE::BGSKeyword* kw)
        {
            if (!form || !kw) return false;
            if constexpr (requires { form->HasKeyword(kw); }) {
                return form->HasKeyword(kw);
            } else {
                return false;
            }
        }

        bool EqualCaseInsensitive(std::string_view a, std::string_view b)
        {
            if (a.size() != b.size()) return false;
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
                    return false;
                }
            }
            return true;
        }
        bool ContainsCaseInsensitive(std::string_view haystack, std::string_view needle)
        {
            if (needle.empty() || haystack.size() < needle.size()) return false;
            for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
                if (EqualCaseInsensitive(haystack.substr(i, needle.size()), needle)) return true;
            }
            return false;
        }
        RE::TESFaction* FindFactionRobust(
            RE::TESDataHandler* data,
            RE::FormID localID,
            const char* pluginName,
            std::initializer_list<const char*> editorIDs,
            const char* exactName,
            const char* nameHint,
            bool logCandidatesOnMiss = false)
        {
            if (!data) return nullptr;
            if (auto* f = data->LookupForm<RE::TESFaction>(localID, pluginName)) {
                return f;
            }
            // ESL-flagged plugins (e.g. ESL-ified SexLab.ESM at FE:xx) have compacted FormIDs <= 0xFFF.
            for (const char* edid : editorIDs) {
                if (edid && *edid) {
                    if (auto* f = RE::TESForm::LookupByEditorID<RE::TESFaction>(edid)) {
                        return f;
                    }
                }
            }
            const auto* targetFile = data->LookupModByName(pluginName);
            if (!targetFile) return nullptr;
            RE::TESFaction* hintMatch = nullptr;
            const auto& factions = data->GetFormArray<RE::TESFaction>();
            std::vector<RE::TESFaction*> pluginFactions;
            for (auto* faction : factions) {
                if (!faction) continue;
                const auto* ownerFile = faction->GetFile(0);
                if (!ownerFile) continue;
                if (ownerFile != targetFile && !EqualCaseInsensitive(ownerFile->fileName, pluginName)) continue;
                pluginFactions.push_back(faction);
                if (const char* edid = faction->GetFormEditorID(); edid && *edid) {
                    for (const char* wanted : editorIDs) {
                        if (wanted && *wanted && EqualCaseInsensitive(edid, wanted)) {
                            return faction;
                        }
                    }
                    if (!hintMatch && nameHint && *nameHint && ContainsCaseInsensitive(edid, nameHint)) {
                        hintMatch = faction;
                    }
                }
                if (const char* fullName = faction->GetName(); fullName && *fullName) {
                    if (exactName && *exactName && EqualCaseInsensitive(fullName, exactName)) {
                        return faction;
                    }
                    if (!hintMatch && nameHint && *nameHint && ContainsCaseInsensitive(fullName, nameHint)) {
                        hintMatch = faction;
                    }
                }
            }
            if (!hintMatch && logCandidatesOnMiss && !pluginFactions.empty()) {
                logger::info("NPC Fixer: {} is loaded ({} faction(s)) but animating faction was not matched; listing up to 12:",
                    pluginName, pluginFactions.size());
                const std::size_t limit = std::min<std::size_t>(pluginFactions.size(), 12u);
                for (std::size_t i = 0; i < limit; ++i) {
                    auto* f = pluginFactions[i];
                    const char* edid = f->GetFormEditorID();
                    const char* nm = f->GetName();
                    logger::info("  {} faction {:08X}: edid='{}', name='{}'",
                        pluginName, f->GetFormID(), edid ? edid : "", nm ? nm : "");
                }
            }
            return hintMatch;
        }

        void Synchronize(FixPolicy::Session::Token value)
        {
            if (value == currentGeneration) return;
            currentGeneration = value;
            acceptLoadEvents.store(false, std::memory_order_relaxed);
            pendingLoadedRaw.clear();
            pendingLoadedActors.clear();
            pendingContainerEvents.clear();
            pendingEquipEvents.clear();
            queue.Reset(); checks.Reset(); repairs.Reset(); discovery.Reset(); scenes.Reset();
            actorGuards.Reset(); bathingGuards.Reset(); cleanInventoryCache.clear(); outfitSlotMaskCache.clear();
            startedAt = Now();
            readyAt = startedAt + config.startupDelay;
            nextScan = readyAt; nextPrune = readyAt + 60;
            nextDeepResetAllowed = 0.0;
            wasInLoadingMenu = false;
        }
        template <class F> void Submit(FixPolicy::Session::Token epoch, F work)
        {
            if (!session.Current(epoch)) return;
            if (const auto tasks = SKSE::GetTaskInterface()) {
                tasks->AddTask([epoch, work = std::move(work)]() {
                    if (!session.Current(epoch)) return;
                    Synchronize(epoch);
                    if (session.Current(epoch)) work();
                });
            }
        }
        RE::TESObjectARMO* GetActorSkin(RE::Actor* actor)
        {
            if (!actor) return nullptr;
            if (const auto base = actor->GetActorBase(); base && base->skin) return base->skin;
            if (const auto race = actor->GetRace(); race && race->skin) return race->skin;
            return nullptr;
        }
        bool IsActorSkinArmor(RE::Actor* actor, const RE::TESForm* form)
        {
            if (!actor || !form) return false;
            if (const auto base = actor->GetActorBase(); base && base->skin == form) return true;
            if (const auto race = actor->GetRace(); race && race->skin == form) return true;
            return false;
        }
        const std::array<RE::BSFixedString, 2>& SkeletonRootNodeNames()
        {
            static const std::array<RE::BSFixedString, 2> names{
                RE::BSFixedString("NPC"),
                RE::BSFixedString("NPC Root [Root]")
            };
            return names;
        }
        bool IsModularChestArmor(RE::TESObjectARMO* armor)
        {
            return armor && (armor->HasPartOf(kModChestPrimarySlot) || armor->HasPartOf(kModChestSecondarySlot));
        }
        bool IsModularPelvisArmor(RE::TESObjectARMO* armor)
        {
            return armor && (armor->HasPartOf(kModPelvisPrimarySlot) || armor->HasPartOf(kModPelvisSecondarySlot));
        }
        bool IsDeviousDeviceArmor(RE::TESObjectARMO* armor)
        {
            if (!armor) return false;
            if (cachedKeywords.resolved) {
                return HasAnyCachedKeyword(armor, cachedKeywords.ddAny, cachedKeywords.ddAnyCount);
            }
            for (const auto kw : {"zad_Lockable", "zad_InventoryDevice", "zad_DeviousHeavyBondage",
                                  "zad_DeviousArmbinder", "zad_DeviousArmbinderElbow", "zad_DeviousYoke",
                                  "zad_DeviousYokeBB", "zad_DeviousStraitJacket", "zad_DeviousPetsuit",
                                  "zad_DeviousSuit", "zad_DeviousBoots", "zad_DeviousGloves", "zad_DeviousHarness",
                                  "zad_DeviousBelt", "zad_DeviousChastityBelt", "zad_DeviousPlugVaginal",
                                  "zad_DeviousPlugAnal", "zad_DeviousPiercingsVaginal", "zad_DeviousCorset", "zad_DeviousBra"}) {
                if (armor->HasKeywordString(kw)) return true;
            }
            return false;
        }
        bool IsHeavyBondageArmor(RE::TESObjectARMO* armor)
        {
            if (!armor) return false;
            if (cachedKeywords.resolved) {
                return HasAnyCachedKeyword(armor, cachedKeywords.ddHeavyBondage, cachedKeywords.ddHeavyBondageCount);
            }
            for (const auto kw : {"zad_DeviousHeavyBondage", "zad_DeviousArmbinder", "zad_DeviousArmbinderElbow",
                                  "zad_DeviousYoke", "zad_DeviousYokeBB", "zad_DeviousStraitJacket", "zad_DeviousPetsuit"}) {
                if (armor->HasKeywordString(kw)) return true;
            }
            return false;
        }
        bool IsPelvisDeviousDeviceArmor(RE::TESObjectARMO* armor)
        {
            if (!IsDeviousDeviceArmor(armor)) return false;
            if (IsModularPelvisArmor(armor)) return true;
            if (cachedKeywords.resolved) {
                return HasAnyCachedKeyword(armor, cachedKeywords.ddPelvis, cachedKeywords.ddPelvisCount);
            }
            for (const auto kw : {"zad_DeviousBelt", "zad_DeviousChastityBelt", "zad_DeviousHarness",
                                  "zad_DeviousSuit", "zad_DeviousPlugVaginal", "zad_DeviousPlugAnal"}) {
                if (armor->HasKeywordString(kw)) return true;
            }
            return false;
        }
        bool IsChestDeviousDeviceArmor(RE::TESObjectARMO* armor)
        {
            if (!IsDeviousDeviceArmor(armor)) return false;
            if (IsModularChestArmor(armor)) return true;
            if (cachedKeywords.resolved) {
                return HasAnyCachedKeyword(armor, cachedKeywords.ddChest, cachedKeywords.ddChestCount);
            }
            for (const auto kw : {"zad_DeviousBra", "zad_DeviousCorset", "zad_DeviousHarness",
                                  "zad_DeviousSuit", "zad_DeviousHeavyBondage", "zad_DeviousStraitJacket", "zad_DeviousPetsuit"}) {
                if (armor->HasKeywordString(kw)) return true;
            }
            return false;
        }
        bool SceneProtected(RE::Actor* actor, double now)
        {
            const auto key = actor->GetHandle().native_handle();
            const auto flags = integrationFlags.load(std::memory_order_relaxed);
            const bool ostimPresent = (flags & 2u) != 0u || ostimFaction != nullptr;
            const bool sexlabPresent = (flags & 4u) != 0u || sexlabFaction != nullptr;
            if (!ostimPresent && !sexlabPresent && !scenes.Active() && !scenes.Protected(now)) {
                return false;
            }
            const bool participantStatesAvailable = (!scenes.OStimActive() || ostimFaction) &&
                                                    (!scenes.SexLabActive() || sexlabFaction);
            if (scenes.Active() && !participantStatesAvailable)
                return actorGuards.Protected(key, now, false, -1, false, true, true, false);
            bool animated{};
            bool graphActive{};
            if (!actor->IsDead() && actor->GetActorRuntimeData().currentProcess) {
                static const RE::BSFixedString kOActive("OActive");
                static const std::array<RE::BSFixedString, 3> kSexLabVars{
                    RE::BSFixedString("SexLabActive"),
                    RE::BSFixedString("SexLabLocked"),
                    RE::BSFixedString("bSexLabIsAnimating")
                };
                if (ostimPresent && actor->GetGraphVariableBool(kOActive, animated) && animated) {
                    graphActive = true;
                }
                if (!graphActive && sexlabPresent) {
                    for (const auto& variable : kSexLabVars) {
                        if (actor->GetGraphVariableBool(variable, animated) && animated) {
                            graphActive = true;
                            break;
                        }
                    }
                }
            }
            const bool ostimMember = ostimFaction && actor->IsInFaction(ostimFaction);
            const auto sexlabRank = sexlabFaction ? actor->GetFactionRank(sexlabFaction, false) : -1;
            return actorGuards.Protected(key, now, ostimMember, sexlabRank,
                graphActive, scenes.Active(), scenes.Protected(now), participantStatesAvailable);
        }
        bool BathingProtected(RE::Actor* actor, double now)
        {
            if (!config.protectBathingActors) return false;
            if (!bathingSpell && !bathingEffects[0] && !bathingEffects[1]) return false;
            bool bathing = bathingSpell && actor->HasSpell(bathingSpell);
            if (!bathing) for (const auto effect : bathingEffects) {
                if (NPCFix::ActorAccess::HasEffect(actor, effect)) { bathing = true; break; }
            }
            return bathingGuards.Protected(actor->GetHandle().native_handle(), now, bathing,
                config.bathingGrace);
        }
        bool IsActorLegitimatelyInvisible(RE::Actor* actor)
        {
            if (!actor) return false;
            if (NPCFix::ActorAccess::IsGhost(actor)) return true;
            if (NPCFix::ActorAccess::GetActorValue(actor, RE::ActorValue::kInvisibility) > 0.0f) return true;
            return NPCFix::ActorAccess::HasEffectArchetype(actor, RE::EffectArchetypes::ArchetypeID::kInvisibility)
                || NPCFix::ActorAccess::HasEffectArchetype(actor, RE::EffectArchetypes::ArchetypeID::kEtherealize);
        }
        bool IsWithinDistanceSq(RE::Actor* actor, float maxDistSq)
        {
            const auto player = RE::PlayerCharacter::GetSingleton();
            if (!actor || !player) return true;
            const auto aCell = actor->GetParentCell();
            const auto pCell = player->GetParentCell();
            if (aCell != pCell) {
                if ((pCell && pCell->IsInteriorCell()) || (aCell && aCell->IsInteriorCell())) return false;
                if (actor->GetWorldspace() != player->GetWorldspace()) return false;
            }
            return actor->GetPosition().GetSquaredDistance(player->GetPosition()) <= maxDistSq;
        }
        bool Humanoid(RE::Actor* actor)
        {
            const auto race = actor->GetRace();
            if (!race) return false;
            for (const auto excluded : excludedSpecialRaces) {
                if (excluded && race == excluded) return false;
            }
            if (cachedKeywords.resolved) {
                if (HasAnyCachedKeyword(race, cachedKeywords.nonHumanoidRaces, cachedKeywords.nonHumanoidCount)) return false;
                if (HasSingleCachedKeyword(race, cachedKeywords.actorTypeNPC)
                    || HasSingleCachedKeyword(race, cachedKeywords.actorTypeHumanoid)) return true;
                if (race->data.flags.any(RE::RACE_DATA::Flag::kPlayable, RE::RACE_DATA::Flag::kFaceGenHead)) return true;
                if (HasSingleCachedKeyword(race, cachedKeywords.actorTypeUndead)
                    || HasSingleCachedKeyword(race, cachedKeywords.actorTypeDaedra)) return false;
            } else {
                for (const auto keyword : {"ActorTypeHorse", "ActorTypeAnimal", "ActorTypeCreature", "ActorTypeDragon",
                                           "ActorTypeDwarven", "ActorTypeTroll", "ActorTypeGiant", "ActorTypeFamiliar"}) {
                    if (race->HasKeywordString(keyword)) return false;
                }
                if (race->HasKeywordString("ActorTypeNPC") || race->HasKeywordString("ActorTypeHumanoid")) return true;
                if (race->data.flags.any(RE::RACE_DATA::Flag::kPlayable, RE::RACE_DATA::Flag::kFaceGenHead)) return true;
                if (race->HasKeywordString("ActorTypeUndead") || race->HasKeywordString("ActorTypeDaedra")) return false;
            }
            const auto base = actor->GetActorBase();
            return base && (base->defaultOutfit || base->sleepOutfit);
        }
        bool IsFollowerActor(RE::Actor* actor)
        {
            if (!actor) return false;
            if (actor->IsPlayerTeammate() || actor->IsCommandedActor()) return true;
            for (const auto faction : followerFactions) {
                if (faction && actor->IsInFaction(faction)) return true;
            }
            return false;
        }
        bool IsInHighProcess(RE::Actor* actor)
        {
            if (!actor) return false;
            const auto proc = actor->GetActorRuntimeData().currentProcess;
            if (!proc) return false;
            if constexpr (requires { proc->InHighProcess(); }) {
                return proc->InHighProcess();
            } else if constexpr (requires { proc->processLevel; }) {
                return proc->processLevel == RE::PROCESS_TYPE::kHigh;
            } else {
                return true;
            }
        }
        bool IsSleepingActor(RE::Actor* actor)
        {
            return NPCFix::ActorAccess::IsSleepingOrBedTransition(
                actor,
                RE::SIT_SLEEP_STATE::kWantToSleep,
                RE::SIT_SLEEP_STATE::kWantToWake);
        }
        const char* ProtectionReason(RE::Actor* actor, double now)
        {
            if (!actor) return "reference unavailable";
            if (actor->IsPlayerRef()) return "player";
            if (actor->IsDeleted() || actor->IsDisabled()) return "deleted/disabled reference";
            const auto cell = actor->GetParentCell();
            if (!cell || !cell->IsAttached()) return "cell not attached";
            const bool dead = actor->IsDead();
            if (dead && NPCFix::ActorAccess::HasExtraDataType(actor, RE::ExtraDataType::kAshPileRef)) {
                return "ash pile / disintegrated corpse";
            }
            if (!dead && !IsInHighProcess(actor)) return "not in high process";
            if (!Humanoid(actor)) return "non-humanoid actor";
            if (!dead && NPCFix::ActorAccess::IsCurrentDialogueSpeaker(actor, RE::MenuTopicManager::GetSingleton())) return "active player dialogue";
            if (!dead && actor->IsInCombat()) return "combat";
            if (!dead && NPCFix::ActorAccess::IsInKillMove(actor)) return "killmove";
            if (!dead && NPCFix::ActorAccess::IsInRagdollState(actor, RE::KNOCK_STATE_ENUM::kNormal)) return "ragdoll/knockdown";
            if (!dead && NPCFix::ActorAccess::IsUnsafeLifeState(actor, RE::ACTOR_LIFE_STATE::kAlive, RE::ACTOR_LIFE_STATE::kRestrained)) {
                return "dying/bleedout/reanimate/unconscious";
            }
            if (config.ignoreFollowers && IsFollowerActor(actor)) {
                return "teammate/commanded/follower actor";
            }
            if (!dead && BathingProtected(actor, now)) return "bathing/redressing protection";
            if (SceneProtected(actor, now)) return "scene/post-scene protection";
            return nullptr;
        }
        bool Eligible(RE::Actor* actor, double now) { return ProtectionReason(actor, now) == nullptr; }

        template <class T>
        const RE::LEVELED_OBJECT* LeveledEntriesData(const T& entries)
        {
            if constexpr (std::is_pointer_v<T>) {
                return entries;
            } else {
                return entries.data();
            }
        }
        bool AddonValidForRace(RE::TESObjectARMA* addon, RE::TESRace* race)
        {
            if (!addon || !race) return false;
            auto* current = race;
            for (int depth = 0; current && depth < 4; ++depth) {
                if (addon->IsValidRace(current)) return true;
                if (current->armorParentRace == current) break;
                current = current->armorParentRace;
            }
            return false;
        }
        bool ArmorHasModelForSlot(RE::Actor* actor, RE::TESObjectARMO* armor, Slot slot, bool requireExactSex = false)
        {
            if (!actor || !armor || !armor->HasPartOf(slot)) return false;
            const auto base = actor->GetActorBase();
            const auto sex = base ? base->GetSex() : RE::SEXES::SEX::kNone;
            if (sex != RE::SEXES::SEX::kMale && sex != RE::SEXES::SEX::kFemale) return false;
            const auto race = actor->GetRace();
            if (!race) return false;
            const auto sexIdx = static_cast<std::size_t>(sex);
            const auto altSexIdx = sexIdx == 0 ? 1u : 0u;
            for (const auto addon : armor->armorAddons) {
                if (!addon || !addon->HasPartOf(slot) || !AddonValidForRace(addon, race)) continue;
                const auto model = addon->bipedModels[sexIdx].GetModel();
                if (model && *model) return true;
                if (!requireExactSex) {
                    const auto fallbackModel = addon->bipedModels[altSexIdx].GetModel();
                    if (fallbackModel && *fallbackModel) return true;
                }
            }
            return false;
        }
        bool UsableArmorForSlot(RE::Actor* actor, RE::TESObjectARMO* armor, Slot slot, bool allowNonPlayable = true, bool requireExactSex = false)
        {
            if (!actor || !armor) return false;
            if (IsActorSkinArmor(actor, armor)) return false;
            if (!allowNonPlayable && !NPCFix::ActorAccess::IsPlayable(armor)) return false;
            return ArmorHasModelForSlot(actor, armor, slot, requireExactSex);
        }
        bool FormTreeContainsArmor(RE::TESForm* form, const RE::TESObjectARMO* target, int depth = 0)
        {
            if (!form || !target || depth > 8) return false;
            if (form == target) return true;
            if (const auto lev = form->As<RE::TESLevItem>()) {
                const auto* data = LeveledEntriesData(lev->entries);
                const auto count = static_cast<std::size_t>(static_cast<std::uint8_t>(lev->numEntries));
                if (!data || count == 0) return false;
                for (std::size_t i = 0; i < count; ++i) {
                    if (FormTreeContainsArmor(data[i].form, target, depth + 1)) return true;
                }
            }
            return false;
        }
        bool OutfitContainsArmor(RE::BGSOutfit* outfit, const RE::TESObjectARMO* target)
        {
            if (!outfit || !target) return false;
            for (const auto item : outfit->outfitItems) {
                if (FormTreeContainsArmor(item, target)) return true;
            }
            return false;
        }
        void CollectOutfitSlotMask(RE::TESForm* form, std::uint8_t& mask, int depth = 0)
        {
            if (!form || depth > 8) return;
            if (const auto armor = form->As<RE::TESObjectARMO>()) {
                if (!armor->HasPartOf(Slot::kBody)) {
                    if (IsModularChestArmor(armor)) mask |= kOutfitHasModChest;
                    if (IsModularPelvisArmor(armor)) mask |= kOutfitHasModPelvis;
                    if (armor->HasPartOf(Slot::kHands)) mask |= kOutfitHasHands;
                    if (armor->HasPartOf(Slot::kFeet)) mask |= kOutfitHasFeet;
                }
                return;
            }
            if (const auto lev = form->As<RE::TESLevItem>()) {
                const auto* data = LeveledEntriesData(lev->entries);
                const auto count = static_cast<std::size_t>(static_cast<std::uint8_t>(lev->numEntries));
                if (!data || count == 0) return;
                for (std::size_t i = 0; i < count; ++i) {
                    CollectOutfitSlotMask(data[i].form, mask, depth + 1);
                    if (mask == (kOutfitHasModChest | kOutfitHasModPelvis | kOutfitHasHands | kOutfitHasFeet)) return;
                }
            }
        }
        std::uint8_t GetOutfitSlotMask(RE::BGSOutfit* outfit)
        {
            if (!outfit) return 0u;
            const auto id = outfit->GetFormID();
            const bool cacheable = (id != 0) && ((id >> 24) != 0xFFu);
            if (cacheable) {
                if (const auto it = outfitSlotMaskCache.find(id); it != outfitSlotMaskCache.end()) {
                    return it->second;
                }
            }
            std::uint8_t mask = 0u;
            for (const auto item : outfit->outfitItems) {
                CollectOutfitSlotMask(item, mask);
                if (mask == (kOutfitHasModChest | kOutfitHasModPelvis | kOutfitHasHands | kOutfitHasFeet)) break;
            }
            if (cacheable) {
                if (outfitSlotMaskCache.size() > 4096) outfitSlotMaskCache.clear();
                outfitSlotMaskCache.emplace(id, mask);
            }
            return mask;
        }
        ResolvedOutfitChoice ResolveOutfitArmor(
            RE::Actor* actor,
            RE::TESForm* form,
            Slot slot,
            bool requirePlayable,
            std::uint16_t maxLevel,
            int depth = 0,
            bool requireExactSex = false,
            std::uint32_t forbiddenSlotMask = 0u)
        {
            if (!form || depth > 8) return {};
            if (const auto armor = form->As<RE::TESObjectARMO>()) {
                if (slot != Slot::kBody && armor->HasPartOf(Slot::kBody)) return {};
                if (forbiddenSlotMask != 0u && (NPCFix::ActorAccess::GetSlotMaskValue(armor) & forbiddenSlotMask) != 0u) return {};
                if (config.protectDeviousDevices && IsDeviousDeviceArmor(armor)) return {};
                return UsableArmorForSlot(actor, armor, slot, !requirePlayable, requireExactSex)
                    ? ResolvedOutfitChoice{armor, true}
                    : ResolvedOutfitChoice{};
            }
            if (const auto lev = form->As<RE::TESLevItem>()) {
                const auto* data = LeveledEntriesData(lev->entries);
                const auto count = static_cast<std::size_t>(static_cast<std::uint8_t>(lev->numEntries));
                if (!data || count == 0) return {};
                const bool listGuaranteed = NPCFix::ActorAccess::GetLeveledChanceNone(lev) == 0;
                ResolvedOutfitChoice bestMatch{};
                std::uint16_t bestLevel = 0;
                ResolvedOutfitChoice fallback{};
                for (std::size_t i = 0; i < count; ++i) {
                    const auto entryLevel = data[i].level;
                    if (entryLevel <= maxLevel) {
                        auto found = ResolveOutfitArmor(actor, data[i].form, slot, requirePlayable, maxLevel, depth + 1, requireExactSex, forbiddenSlotMask);
                        if (found.armor) {
                            found.guaranteed = found.guaranteed && listGuaranteed;
                            if (!bestMatch.armor || (found.guaranteed && !bestMatch.guaranteed)
                                || (found.guaranteed == bestMatch.guaranteed && entryLevel >= bestLevel)) {
                                bestMatch = found;
                                bestLevel = entryLevel;
                            }
                        }
                    } else if (!fallback.armor) {
                        auto found = ResolveOutfitArmor(actor, data[i].form, slot, requirePlayable, maxLevel, depth + 1, requireExactSex, forbiddenSlotMask);
                        if (found.armor) {
                            found.guaranteed = found.guaranteed && listGuaranteed;
                            fallback = found;
                        }
                    }
                }
                return bestMatch.armor ? bestMatch : fallback;
            }
            return {};
        }
        ResolvedOutfitChoice OutfitArmorForSlot(
            RE::Actor* actor,
            RE::BGSOutfit* outfit,
            Slot slot,
            bool requireExactSex = false,
            std::uint32_t forbiddenSlotMask = 0u,
            bool allowNonPlayable = true)
        {
            if (!actor || !outfit) return {};
            const auto actorLevel = std::max<std::uint16_t>(NPCFix::ActorAccess::GetActorLevel(actor), 1u);
            for (const bool requirePlayable : {true, false}) {
                if (!requirePlayable && !allowNonPlayable) break;
                ResolvedOutfitChoice fallbackOptional{};
                for (const auto item : outfit->outfitItems) {
                    const auto choice = ResolveOutfitArmor(actor, item, slot, requirePlayable, actorLevel, 0, requireExactSex, forbiddenSlotMask);
                    if (!choice.armor) continue;
                    if (choice.guaranteed) return choice;
                    if (!fallbackOptional.armor) fallbackOptional = choice;
                }
                if (fallbackOptional.armor) return fallbackOptional;
            }
            return {};
        }
        RE::BGSOutfit* ActiveOutfitForActor(RE::Actor* actor, RE::TESNPC* base)
        {
            if (!actor || !base) return nullptr;
            if (base->sleepOutfit && IsSleepingActor(actor)) {
                return base->sleepOutfit;
            }
            return base->defaultOutfit;
        }
        bool IsSanePointer(const void* ptr)
        {
            return reinterpret_cast<std::uintptr_t>(ptr) > 0x10000u;
        }
        void CollectRelevantArmor(
            RE::Actor* actor,
            bool wantHandsAndFeet,
            bool wantHead,
            bool wantModular,
            bool wantDevious,
            std::vector<ArmorInventoryItem>& out)
        {
            out.clear();
            if (!actor) return;
            const auto matches = [&](RE::TESObjectARMO* armor) {
                if (!armor || IsActorSkinArmor(actor, armor)) return false;
                if (armor->HasPartOf(Slot::kBody)) return true;
                if (wantHandsAndFeet && (armor->HasPartOf(Slot::kHands) || armor->HasPartOf(Slot::kFeet))) return true;
                if (wantHead && armor->HasPartOf(Slot::kHead)) return true;
                if (wantModular && (IsModularChestArmor(armor) || IsModularPelvisArmor(armor))) return true;
                if (wantDevious && IsDeviousDeviceArmor(armor)) return true;
                return false;
            };
            const auto findOrCreate = [&](RE::TESObjectARMO* armor) -> ArmorInventoryItem& {
                for (auto& row : out) {
                    if (row.armor == armor) return row;
                }
                return out.emplace_back(ArmorInventoryItem{armor, 0, 0, false, false});
            };

            // Zero-tbbmalloc-allocation path: read base container + InventoryChanges directly
            // with pointer sanity guards (immune to GetInventory()'s deep-copy overhead & bad ExtraDataList pointers).
            const auto changes = actor->GetInventoryChanges();
            if (IsSanePointer(changes) && IsSanePointer(changes->entryList)) {
                const bool baseOk = NPCFix::ActorAccess::ForEachBaseContainerObject(actor, [&](RE::TESBoundObject* obj, std::int32_t count) {
                    if (const auto armor = obj ? obj->As<RE::TESObjectARMO>() : nullptr; matches(armor)) {
                        findOrCreate(armor).count += count;
                    }
                });
                if (baseOk) {
                    for (auto* entry : *changes->entryList) {
                        if (!IsSanePointer(entry) || !entry->object) continue;
                        const auto armor = entry->object->As<RE::TESObjectARMO>();
                        if (!matches(armor)) continue;
                        auto& row = findOrCreate(armor);
                        row.count += entry->countDelta;
                        if (IsSanePointer(entry->extraLists)) {
                            for (auto* xList : *entry->extraLists) {
                                if (!IsSanePointer(xList)) continue;
                                const bool isWorn = xList->HasType(RE::ExtraDataType::kWorn) || xList->HasType(RE::ExtraDataType::kWornLeft);
                                const bool isBlocked = xList->HasType(RE::ExtraDataType::kCannotWear);
                                if (isWorn) {
                                    row.worn = true;
                                    if (isBlocked) row.wornLocked = true;
                                }
                                if (isBlocked) {
                                    row.blockedCount += NPCFix::ActorAccess::GetExtraListCount(xList);
                                }
                            }
                        }
                    }
                    std::erase_if(out, [](const ArmorInventoryItem& row) { return row.count <= 0; });
                    return;
                }
            }

            // Fallback path for actors whose InventoryChanges has not been initialized yet.
            const auto inventory = actor->GetInventory([&](RE::TESBoundObject& form) {
                return matches(form.As<RE::TESObjectARMO>());
            });
            for (const auto& [form, value] : inventory) {
                const auto& [count, entry] = value;
                const auto armor = form ? form->As<RE::TESObjectARMO>() : nullptr;
                if (!armor || count <= 0 || !entry) continue;
                ArmorInventoryItem row{armor, count, 0, false, false};
                if (IsSanePointer(entry->extraLists)) {
                    for (auto* xList : *entry->extraLists) {
                        if (!IsSanePointer(xList)) continue;
                        const bool isBlocked = xList->HasType(RE::ExtraDataType::kCannotWear);
                        const bool isWorn = xList->HasType(RE::ExtraDataType::kWorn) || xList->HasType(RE::ExtraDataType::kWornLeft);
                        if (isWorn) {
                            row.worn = true;
                            if (isBlocked) row.wornLocked = true;
                        }
                        if (isBlocked) row.blockedCount += NPCFix::ActorAccess::GetExtraListCount(xList);
                    }
                }
                out.push_back(row);
            }
        }
        RE::ExtraDataList* ResolveLiveEquipExtraData(RE::Actor* actor, RE::TESObjectARMO* armor, bool wantWorn)
        {
            if (!actor || !armor) return nullptr;
            const auto changes = actor->GetInventoryChanges();
            if (!IsSanePointer(changes) || !IsSanePointer(changes->entryList)) return nullptr;
            for (auto* entry : *changes->entryList) {
                if (!IsSanePointer(entry) || entry->object != armor || !IsSanePointer(entry->extraLists) || entry->extraLists->empty()) continue;
                bool hasBlocked = false;
                RE::ExtraDataList* wornMatch = nullptr;
                RE::ExtraDataList* unblockedMatch = nullptr;
                std::size_t validCount = 0;
                for (auto* xList : *entry->extraLists) {
                    if (!IsSanePointer(xList)) continue;
                    ++validCount;
                    const bool isBlocked = xList->HasType(RE::ExtraDataType::kCannotWear);
                    const bool isWorn = xList->HasType(RE::ExtraDataType::kWorn) || xList->HasType(RE::ExtraDataType::kWornLeft);
                    if (isBlocked) hasBlocked = true;
                    if (isWorn && !wornMatch) wornMatch = xList;
                    if (!isWorn && !isBlocked && !unblockedMatch) unblockedMatch = xList;
                }
                (void)validCount;
                if (wantWorn) return wornMatch;
                return hasBlocked ? unblockedMatch : nullptr;
            }
            return nullptr;
        }
        bool ClearCannotWearOnUnwornItem(RE::Actor* actor, RE::TESObjectARMO* armor)
        {
            if (!actor || !armor) return false;
            const auto changes = actor->GetInventoryChanges();
            if (!IsSanePointer(changes) || !IsSanePointer(changes->entryList)) return false;
            bool cleared = false;
            for (auto* entry : *changes->entryList) {
                if (!IsSanePointer(entry) || entry->object != armor || !IsSanePointer(entry->extraLists)) continue;
                for (auto* xList : *entry->extraLists) {
                    if (!IsSanePointer(xList)) continue;
                    const bool isWorn = xList->HasType(RE::ExtraDataType::kWorn) || xList->HasType(RE::ExtraDataType::kWornLeft);
                    if (isWorn) continue;
                    cleared |= NPCFix::ActorAccess::RemoveExtraDataType(xList, RE::ExtraDataType::kCannotWear);
                }
            }
            return cleared;
        }
        bool IsZeroScale(const RE::NiAVObject* node)
        {
            return node && (!std::isfinite(node->local.scale) || node->local.scale <= kMinValidNodeScale);
        }
        bool IsBetterFallbackArmor(RE::TESObjectARMO* candidate, RE::TESObjectARMO* current)
        {
            if (!candidate) return false;
            if (!current) return true;
            const auto candRating = NPCFix::ActorAccess::GetArmorRatingValue(candidate);
            const auto currRating = NPCFix::ActorAccess::GetArmorRatingValue(current);
            if (candRating != currRating) return candRating > currRating;
            const auto candValue = NPCFix::ActorAccess::GetGoldValueSafe(candidate);
            const auto currValue = NPCFix::ActorAccess::GetGoldValueSafe(current);
            if (candValue != currValue) return candValue > currValue;
            return candidate->GetFormID() < current->GetFormID();
        }
        bool IsPreferredWornChoice(RE::TESObjectARMO* candidate, RE::TESObjectARMO* current, RE::TESForm* bipedItem)
        {
            if (!candidate) return false;
            if (!current) return true;
            if (candidate == bipedItem) return true;
            if (current == bipedItem) return false;
            const bool candPlayable = NPCFix::ActorAccess::IsPlayable(candidate);
            const bool currPlayable = NPCFix::ActorAccess::IsPlayable(current);
            if (candPlayable != currPlayable) return candPlayable;
            return IsBetterFallbackArmor(candidate, current);
        }
        template <class BipedPtr>
        RE::NiAVObject* FindActiveCloneForAddonInBiped(
            const BipedPtr& biped,
            RE::BIPED_OBJECTS::BIPED_OBJECT skipIndex,
            RE::TESForm* item,
            RE::TESObjectARMA* addon,
            const RE::TESModel* part,
            bool allowItemOnlyMatch)
        {
            // Multi-slot armor/skin addons (e.g. gauntlets occupying kHands + kForearms,
            // boots occupying kFeet + kCalves, or cuirasses covering kBody + kForearms)
            // normally store their single partClone only on the primary biped slot.
            if (!biped || !item) return nullptr;
            for (std::size_t i = 0; i < RE::BIPED_OBJECTS::kTotal; ++i) {
                if (i == static_cast<std::size_t>(skipIndex)) continue;
                const auto& other = biped->objects[i];
                if (!other.partClone || other.item != item) continue;
                if (allowItemOnlyMatch) return other.partClone.get();
                if (addon) {
                    if (other.addon == addon) return other.partClone.get();
                } else if (part) {
                    if (other.part == part) return other.partClone.get();
                } else {
                    return other.partClone.get();
                }
            }
            return nullptr;
        }
        template <class BipedPtr>
        bool HasActiveCloneForAddonInBiped(
            const BipedPtr& biped,
            RE::BIPED_OBJECTS::BIPED_OBJECT skipIndex,
            RE::TESForm* item,
            RE::TESObjectARMA* addon,
            const RE::TESModel* part,
            bool allowItemOnlyMatch)
        {
            return FindActiveCloneForAddonInBiped(biped, skipIndex, item, addon, part, allowItemOnlyMatch) != nullptr;
        }
        template <class BipedPtr>
        bool IsHeadCoveredByHelmetInBiped(const BipedPtr& biped, RE::TESObjectARMO* skin, bool legitInvisible)
        {
            if (!biped) return false;
            const auto& headObj = biped->objects[RE::BIPED_OBJECTS::kHead];
            const auto headArmor = headObj.item ? headObj.item->As<RE::TESObjectARMO>() : nullptr;
            if (!headArmor || headArmor == skin || !headArmor->HasPartOf(Slot::kHead)) return false;
            RE::NiAVObject* helmetClone = headObj.partClone ? headObj.partClone.get()
                : FindActiveCloneForAddonInBiped(biped, RE::BIPED_OBJECTS::kHead, headObj.item, headObj.addon, headObj.part, true);
            return helmetClone && helmetClone->parent
                && (legitInvisible || !NPCFix::ActorAccess::IsNodeCulled(helmetClone));
        }

        struct EquipTask
        {
            RE::TESObjectARMO* armor{};
            bool addItem{};
            bool reEquipDesync{};
            bool unequipOnly{};
            bool clearCannotWear{};
            bool Any() const { return armor != nullptr; }
        };

        struct QuickProbe
        {
            FixPolicy::ActorStateSnapshot snapshot{};
            RE::TESNPC* base{};
            RE::TESObjectARMO* skin{};
            std::decay_t<decltype(std::declval<RE::Actor*>()->GetBiped())> biped{};
            RE::TESForm* bodyItem{};
            RE::TESObjectARMO* bodyArmor{};
            bool usableBodyArmor{};
            RE::TESForm* handsItem{};
            RE::TESObjectARMO* handsArmor{};
            bool usableHandsArmor{};
            bool hasHandsClone{};
            RE::TESForm* feetItem{};
            RE::TESObjectARMO* feetArmor{};
            bool usableFeetArmor{};
            bool hasFeetClone{};
            bool legitInvisible{};
            std::uint32_t chestPrimaryForm{};
            std::uint32_t chestSecondaryForm{};
            std::uint32_t pelvisPrimaryForm{};
            std::uint32_t pelvisSecondaryForm{};
            bool chestPrimaryOccupiedByOther{};
            bool chestSecondaryOccupiedByOther{};
            bool hasValidChestClone{};
            bool pelvisPrimaryOccupiedByOther{};
            bool pelvisSecondaryOccupiedByOther{};
            bool hasValidPelvisClone{};
            bool headCoveredByHelmet{};
            bool sleeping{};
            bool needsHandsOrFeetCheck{};
            bool needsModularPelvisCheck{};
            bool hasDetachedNode{};
            float alpha{1.0f};
        };

        CleanInventorySignature MakeCleanSignature(const QuickProbe& probe)
        {
            return CleanInventorySignature{
                probe.snapshot.dead,
                probe.sleeping,
                probe.snapshot.hasRoot,
                probe.snapshot.missingFace,
                probe.snapshot.hasBodyArmor,
                probe.snapshot.hasBodyClone,
                probe.hasHandsClone,
                probe.hasFeetClone,
                probe.hasValidChestClone,
                probe.hasValidPelvisClone,
                probe.snapshot.bodyItemForm,
                probe.snapshot.handsItemForm,
                probe.snapshot.feetItemForm,
                probe.chestPrimaryForm,
                probe.chestSecondaryForm,
                probe.pelvisPrimaryForm,
                probe.pelvisSecondaryForm,
                probe.snapshot.refreshMask,
                probe.snapshot.brokenPartMask
            };
        }

        QuickProbe ProbeActorState(RE::Actor* actor)
        {
            QuickProbe probe;
            const bool dead = actor->IsDead();
            probe.snapshot.dead = dead;
            const auto root = actor->Get3D();
            probe.snapshot.hasRoot = (root != nullptr);
            if (!root) return probe;

            probe.base = actor->GetActorBase();
            if (!probe.base) return probe;
            probe.skin = GetActorSkin(actor);
            probe.sleeping = IsSleepingActor(actor);
            probe.legitInvisible = IsActorLegitimatelyInvisible(actor);

            if (config.AllowModels(dead)) {
                if (!probe.legitInvisible && NPCFix::ActorAccess::IsNodeCulled(root)) {
                    probe.snapshot.refreshMask |= FixPolicy::RefreshReason::CulledNode;
                }
                if (IsZeroScale(root)) {
                    probe.snapshot.refreshMask |= FixPolicy::RefreshReason::DetachedOrZeroScale;
                }
                for (const auto& boneName : SkeletonRootNodeNames()) {
                    if (const auto skelNode = NPCFix::ActorAccess::FindChildByName(root, boneName)) {
                        if (IsZeroScale(skelNode)) {
                            probe.snapshot.refreshMask |= FixPolicy::RefreshReason::DetachedOrZeroScale;
                        }
                        if (!probe.legitInvisible && NPCFix::ActorAccess::IsNodeCulled(skelNode)) {
                            probe.snapshot.refreshMask |= FixPolicy::RefreshReason::CulledNode;
                        }
                    }
                }
                if (!probe.legitInvisible && IsWithinDistanceSq(actor, kAlphaCheckMaxDistSq)) {
                    probe.alpha = NPCFix::ActorAccess::GetActorAlpha(actor);
                    if (probe.alpha <= kZeroAlphaThreshold) {
                        probe.snapshot.refreshMask |= FixPolicy::RefreshReason::ZeroAlpha;
                    }
                }
            }

            probe.biped = actor->GetBiped();
            probe.headCoveredByHelmet = IsHeadCoveredByHelmetInBiped(probe.biped, probe.skin, probe.legitInvisible);

            if (!dead) {
                const auto faceNode = actor->GetFaceNodeSkinned();
                if (!faceNode) {
                    probe.snapshot.missingFace = probe.base->GetCurrentHeadPartByType(RE::BGSHeadPart::HeadPartType::kFace) != nullptr;
                } else if (config.AllowModels(false) && !probe.headCoveredByHelmet) {
                    const auto faceVis = NPCFix::ActorAccess::InspectSubtreeVisibility(faceNode, kMinValidNodeScale);
                    if (!faceNode->parent) probe.hasDetachedNode = true;
                    if (!faceNode->parent || IsZeroScale(faceNode) || faceVis.AllGeometriesZeroScale()
                        || NPCFix::ActorAccess::HasCollapsedAncestorBone(faceNode, root, kMinValidNodeScale)) {
                        probe.snapshot.refreshMask |= FixPolicy::RefreshReason::DetachedOrZeroScale;
                    }
                    if (!probe.legitInvisible && (NPCFix::ActorAccess::IsNodeCulled(faceNode) || faceVis.AllGeometriesCulled() || NPCFix::ActorAccess::HasCulledAncestorNode(faceNode, root))) {
                        probe.snapshot.refreshMask |= FixPolicy::RefreshReason::CulledNode;
                    }
                }
            }

            if (!probe.biped) {
                if (config.AllowModels(dead) && (!dead || config.useDeep3DReset)) {
                    probe.snapshot.refreshMask |= FixPolicy::RefreshReason::MissingBiped;
                }
                return probe;
            }

            for (const auto& check : kCheckedBipedSlots) {
                if (check.objectIndex >= RE::BIPED_OBJECTS::kTotal) continue;
                const auto& obj = probe.biped->objects[check.objectIndex];
                const auto* model = obj.part ? obj.part->GetModel() : nullptr;
                auto* itemArmor = obj.item ? obj.item->As<RE::TESObjectARMO>() : nullptr;
                const bool isSkinItem = itemArmor && itemArmor == probe.skin;
                // Non-skin multi-slot armors (e.g. robes covering body+hands, gauntlets covering hands+forearms)
                // store their rendered partClone on their primary slot only; skin keeps separate body/hands/feet addons.
                const bool allowItemOnlyMatch = !isSkinItem && (check.isSecondarySlot
                    || (itemArmor && !check.isBody && (itemArmor->HasPartOf(Slot::kBody) || IsModularChestArmor(itemArmor) || IsModularPelvisArmor(itemArmor))));
                const bool clonePresentHere = (obj.partClone != nullptr);
                const bool clonePresentShared = !clonePresentHere
                    && HasActiveCloneForAddonInBiped(probe.biped, check.objectIndex, obj.item, obj.addon, obj.part, allowItemOnlyMatch);
                const bool hasAnyClone = clonePresentHere || clonePresentShared;

                if (check.isBody) {
                    probe.bodyItem = obj.item;
                    probe.bodyArmor = itemArmor;
                    probe.usableBodyArmor = probe.bodyArmor && UsableArmorForSlot(actor, probe.bodyArmor, Slot::kBody);
                    probe.snapshot.hasBodyArmor = probe.usableBodyArmor;
                    probe.snapshot.hasBodyClone = hasAnyClone;
                    probe.snapshot.bodyItemForm = obj.item ? obj.item->GetFormID() : 0;
                } else if (check.objectIndex == RE::BIPED_OBJECTS::kHands) {
                    probe.handsItem = obj.item;
                    probe.handsArmor = itemArmor;
                    probe.usableHandsArmor = probe.handsArmor && UsableArmorForSlot(actor, probe.handsArmor, Slot::kHands);
                    probe.hasHandsClone = hasAnyClone;
                    probe.snapshot.handsItemForm = obj.item ? obj.item->GetFormID() : 0;
                } else if (check.objectIndex == RE::BIPED_OBJECTS::kFeet) {
                    probe.feetItem = obj.item;
                    probe.feetArmor = itemArmor;
                    probe.usableFeetArmor = probe.feetArmor && UsableArmorForSlot(actor, probe.feetArmor, Slot::kFeet);
                    probe.hasFeetClone = hasAnyClone;
                    probe.snapshot.feetItemForm = obj.item ? obj.item->GetFormID() : 0;
                }

                if (!config.AllowModels(dead)) continue;
                // Corpses with loaded 3D/biped are not ghost corpses; ragdoll/gore/dismemberment mods
                // legitimately alter or clear partClones, and calling Update3DModel() on a loaded corpse
                // tears down the ragdoll and makes the corpse vanish.
                if (dead) continue;

                const bool hasAssignedArmorModel = (itemArmor != nullptr) && (model && *model);
                const bool nakedBodyExpectsSkin = check.isBody && !obj.item && probe.skin && ArmorHasModelForSlot(actor, probe.skin, Slot::kBody);
                if (!hasAssignedArmorModel && !nakedBodyExpectsSkin) continue;

                if (!clonePresentHere) {
                    if (!clonePresentShared) {
                        probe.snapshot.brokenPartMask |= check.bit;
                        probe.snapshot.refreshMask |= check.isBody
                            ? FixPolicy::RefreshReason::MissingBodyClone
                            : FixPolicy::RefreshReason::MissingPartClone;
                    }
                } else {
                    const auto vis = NPCFix::ActorAccess::InspectSubtreeVisibility(obj.partClone.get(), kMinValidNodeScale);
                    if (!obj.partClone->parent) probe.hasDetachedNode = true;
                    if (!obj.partClone->parent || IsZeroScale(obj.partClone.get()) || vis.AllGeometriesZeroScale()
                        || NPCFix::ActorAccess::HasCollapsedAncestorBone(obj.partClone.get(), root, kMinValidNodeScale)) {
                        probe.snapshot.brokenPartMask |= check.bit;
                        probe.snapshot.refreshMask |= FixPolicy::RefreshReason::DetachedOrZeroScale;
                    }
                    if (!probe.legitInvisible && (NPCFix::ActorAccess::IsNodeCulled(obj.partClone.get()) || vis.AllGeometriesCulled() || NPCFix::ActorAccess::HasCulledAncestorNode(obj.partClone.get(), root))) {
                        probe.snapshot.brokenPartMask |= check.bit;
                        probe.snapshot.refreshMask |= FixPolicy::RefreshReason::CulledNode;
                    }
                }
            }

            if (config.AllowHandsAndFeet(dead)) {
                const bool bodyCoversHands = probe.usableBodyArmor && probe.bodyArmor->HasPartOf(Slot::kHands);
                const bool bodyCoversFeet = probe.usableBodyArmor && probe.bodyArmor->HasPartOf(Slot::kFeet);
                const bool handsHasBrokenNonSkin = probe.handsArmor && probe.handsArmor != probe.skin && !probe.usableHandsArmor && !probe.hasHandsClone;
                const bool feetHasBrokenNonSkin = probe.feetArmor && probe.feetArmor != probe.skin && !probe.usableFeetArmor && !probe.hasFeetClone;
                if (handsHasBrokenNonSkin || feetHasBrokenNonSkin) {
                    probe.needsHandsOrFeetCheck = true;
                } else if (!probe.sleeping && ((!probe.usableHandsArmor && !bodyCoversHands) || (!probe.usableFeetArmor && !bodyCoversFeet))) {
                    probe.needsHandsOrFeetCheck = true;
                }
            }

            if (config.respectModularOutfits && !dead) {
                auto inspectModularBipedSlot = [&](std::size_t idx, Slot slot, std::uint32_t& outForm, bool* outOccupiedByOther, bool* outValidClone) {
                    if (idx >= RE::BIPED_OBJECTS::kTotal) return;
                    const auto& obj = probe.biped->objects[idx];
                    if (!obj.item || IsActorSkinArmor(actor, obj.item)) {
                        outForm = 0u;
                        return;
                    }
                    outForm = obj.item->GetFormID();
                    auto* itemArmor = obj.item->As<RE::TESObjectARMO>();
                    const bool isDD = config.protectDeviousDevices && itemArmor && IsDeviousDeviceArmor(itemArmor);
                    const bool playableModular = itemArmor && !isDD
                        && !itemArmor->HasPartOf(Slot::kBody)
                        && NPCFix::ActorAccess::IsPlayable(itemArmor)
                        && UsableArmorForSlot(actor, itemArmor, slot, false, true);
                    if (!playableModular) {
                        if (outOccupiedByOther) *outOccupiedByOther = true;
                        return;
                    }
                    auto* activeClone = obj.partClone ? obj.partClone.get()
                        : FindActiveCloneForAddonInBiped(probe.biped, static_cast<RE::BIPED_OBJECTS::BIPED_OBJECT>(idx), obj.item, obj.addon, obj.part, true);
                    if (activeClone && outValidClone) *outValidClone = true;
                    if (activeClone && config.AllowModels(false)) {
                        const auto vis = NPCFix::ActorAccess::InspectSubtreeVisibility(activeClone, kMinValidNodeScale);
                        if (!activeClone->parent) probe.hasDetachedNode = true;
                        if (!activeClone->parent || IsZeroScale(activeClone) || vis.AllGeometriesZeroScale()
                            || NPCFix::ActorAccess::HasCollapsedAncestorBone(activeClone, root, kMinValidNodeScale)) {
                            probe.snapshot.refreshMask |= FixPolicy::RefreshReason::DetachedOrZeroScale;
                        }
                        if (!probe.legitInvisible && (NPCFix::ActorAccess::IsNodeCulled(activeClone) || vis.AllGeometriesCulled()
                            || NPCFix::ActorAccess::HasCulledAncestorNode(activeClone, root))) {
                            probe.snapshot.refreshMask |= FixPolicy::RefreshReason::CulledNode;
                        }
                    }
                };
                bool valid46 = false, valid56 = false;
                inspectModularBipedSlot(kModChestPrimaryIndex, kModChestPrimarySlot, probe.chestPrimaryForm, &probe.chestPrimaryOccupiedByOther, &valid46);
                inspectModularBipedSlot(kModChestSecondaryIndex, kModChestSecondarySlot, probe.chestSecondaryForm, &probe.chestSecondaryOccupiedByOther, &valid56);
                probe.hasValidChestClone = valid46 || valid56;
                bool valid49 = false, valid52 = false;
                inspectModularBipedSlot(kModPelvisPrimaryIndex, kModPelvisPrimarySlot, probe.pelvisPrimaryForm, &probe.pelvisPrimaryOccupiedByOther, &valid49);
                inspectModularBipedSlot(kModPelvisSecondaryIndex, kModPelvisSecondarySlot, probe.pelvisSecondaryForm, &probe.pelvisSecondaryOccupiedByOther, &valid52);
                probe.hasValidPelvisClone = valid49 || valid52;

                const bool chestDesynced =
                    (probe.chestPrimaryForm != 0u && !probe.chestPrimaryOccupiedByOther && !valid46)
                    || (probe.chestSecondaryForm != 0u && !probe.chestSecondaryOccupiedByOther && !valid56);
                const bool bodyCoversPelvis = probe.usableBodyArmor
                    && (probe.bodyArmor->HasPartOf(kModPelvisPrimarySlot) || probe.bodyArmor->HasPartOf(kModPelvisSecondarySlot));
                const bool slot52NeedsCheck = !valid52 && !probe.pelvisSecondaryOccupiedByOther;
                const bool slot49NeedsCheck = !probe.hasValidPelvisClone && !probe.pelvisPrimaryOccupiedByOther;
                if (config.AllowClothing(dead)
                    && (chestDesynced || (!probe.sleeping && !bodyCoversPelvis && (slot52NeedsCheck || slot49NeedsCheck)))) {
                    probe.needsModularPelvisCheck = true;
                }
            }

            return probe;
        }

        struct Inspection
        {
            std::uint32_t refreshMask{FixPolicy::RefreshReason::None};
            FixPolicy::ActorStateSnapshot snapshot{};
            EquipTask unequipBrokenBodyTask{};
            EquipTask unequipBrokenHandsTask{};
            EquipTask unequipBrokenFeetTask{};
            EquipTask bodyTask{};
            EquipTask modularChestTask{};
            EquipTask modularPelvisTask{};
            EquipTask handsTask{};
            EquipTask feetTask{};
            bool usedInventory{};
            bool headCovered{};
            bool modularOutfitDetected{};
            bool bodyCoversHands{};
            bool bodyCoversFeet{};
            bool sleeping{};
            bool follower{};
            bool usingFurniture{};
            bool hasDetachedNode{};
            std::uint32_t bipedPelvis49Form{};
            std::uint32_t bipedPelvis52Form{};
            bool pelvis49Blocked{};
            bool pelvis52Blocked{};
            float alpha{1.0f};

            bool refresh() const { return refreshMask != FixPolicy::RefreshReason::None; }
            bool hasEquipTask() const
            {
                return unequipBrokenBodyTask.Any() || unequipBrokenHandsTask.Any() || unequipBrokenFeetTask.Any()
                    || bodyTask.Any() || modularChestTask.Any() || modularPelvisTask.Any()
                    || handsTask.Any() || feetTask.Any();
            }
            bool needsAction() const { return refresh() || hasEquipTask(); }
        };

        Inspection Inspect(RE::Actor* actor, bool diagnostic = false, bool bypassDistance = false, bool allowCleanCache = false, bool allowClearLocked = false)
        {
            Inspection result;
            const auto probe = ProbeActorState(actor);
            result.snapshot = probe.snapshot;
            result.refreshMask = probe.snapshot.refreshMask;
            result.headCovered = probe.headCoveredByHelmet;
            result.sleeping = probe.sleeping;
            result.follower = IsFollowerActor(actor);
            result.usingFurniture = !probe.snapshot.dead && NPCFix::ActorAccess::IsUsingFurniture(actor, RE::SIT_SLEEP_STATE::kNormal);
            result.hasDetachedNode = probe.hasDetachedNode;
            result.bipedPelvis49Form = probe.pelvisPrimaryForm;
            result.bipedPelvis52Form = probe.pelvisSecondaryForm;
            result.pelvis49Blocked = probe.pelvisPrimaryOccupiedByOther;
            result.pelvis52Blocked = probe.pelvisSecondaryOccupiedByOther;
            result.alpha = probe.alpha;
            const bool dead = probe.snapshot.dead;

            if (!probe.snapshot.hasRoot) {
                const float maxDistSq = dead ? kMissing3DDeadMaxDistSq : kMissing3DLivingMaxDistSq;
                const bool canReloadThisActor = !dead || config.useDeep3DReset;
                if (config.AllowModels(dead) && (diagnostic || (canReloadThisActor && (bypassDistance || IsWithinDistanceSq(actor, maxDistSq))))) {
                    result.refreshMask |= FixPolicy::RefreshReason::Missing3D;
                }
                result.snapshot.refreshMask = result.refreshMask;
                return result;
            }
            const auto base = probe.base;
            if (!base) return result;

            const bool missingHead = probe.snapshot.missingFace;
            const bool fixClothing = config.AllowClothing(dead);
            const bool fixHandsAndFeet = config.AllowHandsAndFeet(dead);
            const bool allowModels = config.AllowModels(dead);
            if (!fixClothing && !missingHead && !allowModels) return result;
            // Dead corpses with bDressCorpses=0 need only root/model checks (already done in ProbeActorState);
            // skip inventory scans and never unequip armor on gore/dismembered corpses.
            if (dead && !fixClothing && !diagnostic) {
                result.usedInventory = false;
                result.snapshot.refreshMask = result.refreshMask;
                return result;
            }

            const auto actorHandle = actor->GetHandle();
            const auto actorKey = actorHandle ? actorHandle.native_handle() : 0u;
            const auto cleanSig = MakeCleanSignature(probe);

            if (allowCleanCache && !diagnostic && !bypassDistance && actorKey != 0 && result.refreshMask == FixPolicy::RefreshReason::None) {
                if (const auto it = cleanInventoryCache.find(actorKey); it != cleanInventoryCache.end() && it->second.signature == cleanSig) {
                    result.usedInventory = false;
                    result.snapshot.refreshMask = result.refreshMask;
                    return result;
                }
            }

            const auto& biped = probe.biped;
            const FixPolicy::InventoryDecisionInput invDecision{
                diagnostic,
                static_cast<bool>(biped),
                probe.usableBodyArmor,
                probe.snapshot.hasBodyClone,
                missingHead,
                result.refreshMask != FixPolicy::RefreshReason::None,
                probe.needsHandsOrFeetCheck || probe.needsModularPelvisCheck
            };
            if (!FixPolicy::ShouldRunFullInventory(invDecision)) {
                result.usedInventory = false;
                result.snapshot.refreshMask = result.refreshMask;
                return result;
            }

            result.usedInventory = true;
            static std::vector<ArmorInventoryItem> inventory;
            if (inventory.capacity() < 16) inventory.reserve(16);
            CollectRelevantArmor(actor, fixHandsAndFeet, missingHead, config.respectModularOutfits, config.protectDeviousDevices, inventory);

            RE::TESObjectARMO* wornBody{};
            RE::TESObjectARMO* brokenWornBody{};
            RE::TESObjectARMO* wornHands{};
            RE::TESObjectARMO* brokenWornHands{};
            RE::TESObjectARMO* wornFeet{};
            RE::TESObjectARMO* brokenWornFeet{};
            bool headCovered = probe.headCoveredByHelmet;
            bool wornModularChest = false;
            bool wornModularPelvis = false;
            bool wornPelvis49 = false;
            bool wornPelvis52 = false;
            bool hasUnwornModularChest = false;
            bool hasUnwornModularPelvis = false;
            bool hasUnwornPelvis52 = false;
            bool hasUnwornHands = false;
            bool hasUnwornFeet = false;
            RE::TESObjectARMO* wornModularChestArmor{};
            RE::TESObjectARMO* wornModularPelvisArmor{};
            bool handsLockedByBondage = false;
            bool pelvisLockedByDD = false;
            bool chestLockedByDD = false;
            std::uint32_t ddWornSlotMask = 0u;
            std::uint32_t wornNonPlayableSlotMask = 0u;

            for (const auto& item : inventory) {
                const auto armor = item.armor;
                if (!armor || item.count <= 0) continue;
                const bool isBody = armor->HasPartOf(Slot::kBody);
                const bool isHands = !isBody && armor->HasPartOf(Slot::kHands);
                const bool isFeet = !isBody && armor->HasPartOf(Slot::kFeet);
                const bool isModChest = !isBody && IsModularChestArmor(armor);
                const bool isModPelvis = !isBody && IsModularPelvisArmor(armor);
                const bool playable = NPCFix::ActorAccess::IsPlayable(armor);
                const bool isDD = config.protectDeviousDevices && IsDeviousDeviceArmor(armor);

                if (diagnostic && (isBody || isHands || isFeet || isModChest || isModPelvis)) {
                    const bool usableModC = isModChest && (UsableArmorForSlot(actor, armor, kModChestPrimarySlot, false, true)
                        || UsableArmorForSlot(actor, armor, kModChestSecondarySlot, false, true));
                    const bool usableModP = isModPelvis && (UsableArmorForSlot(actor, armor, kModPelvisPrimarySlot, false, true)
                        || UsableArmorForSlot(actor, armor, kModPelvisSecondarySlot, false, true));
                    logger::info("NPC {:08X}: armor {:08X} (body={}, hands={}, feet={}, modC={}, modP={}, slots=0x{:08X}), count={}, blocked={}, worn={}, playable={}, dd={}, usable={}/{}/{}/{}/{}",
                        actor->GetFormID(), armor->GetFormID(), isBody, isHands, isFeet, isModChest, isModPelvis,
                        NPCFix::ActorAccess::GetSlotMaskValue(armor),
                        item.count, item.blockedCount, item.worn, playable, isDD,
                        isBody ? UsableArmorForSlot(actor, armor, Slot::kBody) : false,
                        isHands ? UsableArmorForSlot(actor, armor, Slot::kHands) : false,
                        isFeet ? UsableArmorForSlot(actor, armor, Slot::kFeet) : false,
                        usableModC,
                        usableModP);
                }
                if (!item.worn) {
                    if (!isDD) {
                        if (isHands) hasUnwornHands = true;
                        if (isFeet) hasUnwornFeet = true;
                        if (playable) {
                            if (isModChest) hasUnwornModularChest = true;
                            if (isModPelvis) {
                                hasUnwornModularPelvis = true;
                                if (armor->HasPartOf(kModPelvisSecondarySlot)) hasUnwornPelvis52 = true;
                            }
                        }
                    }
                    continue;
                }

                if (isDD) {
                    ddWornSlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(armor);
                    if (IsHeavyBondageArmor(armor)) handsLockedByBondage = true;
                    if (IsPelvisDeviousDeviceArmor(armor)) pelvisLockedByDD = true;
                    if (IsChestDeviousDeviceArmor(armor)) chestLockedByDD = true;
                } else if (!playable && !isBody) {
                    // Track worn non-playable inventory items (e.g. male SOS/TNG schlong on Slot 52)
                    // without letting non-inventory female skin/genital overlays block bikini bottoms.
                    wornNonPlayableSlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(armor);
                }
                if (config.respectModularOutfits && playable && !isDD) {
                    if (isModChest
                        && (UsableArmorForSlot(actor, armor, kModChestPrimarySlot, false, true)
                            || UsableArmorForSlot(actor, armor, kModChestSecondarySlot, false, true))) {
                        wornModularChest = true;
                        if (!wornModularChestArmor || IsBetterFallbackArmor(armor, wornModularChestArmor)) {
                            wornModularChestArmor = armor;
                        }
                    }
                    if (isModPelvis) {
                        const bool usable49 = UsableArmorForSlot(actor, armor, kModPelvisPrimarySlot, false, true);
                        const bool usable52 = UsableArmorForSlot(actor, armor, kModPelvisSecondarySlot, false, true);
                        if (usable49 || usable52) {
                            wornModularPelvis = true;
                            if (usable49) wornPelvis49 = true;
                            if (usable52) wornPelvis52 = true;
                            if (!wornModularPelvisArmor || IsBetterFallbackArmor(armor, wornModularPelvisArmor)) {
                                wornModularPelvisArmor = armor;
                            }
                        }
                    }
                }

                if (isBody) {
                    if (UsableArmorForSlot(actor, armor, Slot::kBody, true)) {
                        if (IsPreferredWornChoice(armor, wornBody, probe.bodyItem)) {
                            wornBody = armor;
                        }
                    } else if (biped && !probe.snapshot.hasBodyClone && playable && !item.wornLocked && !isDD
                        && (probe.bodyItem == armor || probe.bodyItem == nullptr)) {
                        brokenWornBody = armor;
                    }
                }
                if (isHands) {
                    if (UsableArmorForSlot(actor, armor, Slot::kHands, true)) {
                        if (IsPreferredWornChoice(armor, wornHands, probe.handsItem)) {
                            wornHands = armor;
                        }
                    } else if (biped && !probe.hasHandsClone && playable && !item.wornLocked && !isDD
                        && (probe.handsItem == armor || probe.handsItem == nullptr)) {
                        brokenWornHands = armor;
                    }
                }
                if (isFeet) {
                    if (UsableArmorForSlot(actor, armor, Slot::kFeet, true)) {
                        if (IsPreferredWornChoice(armor, wornFeet, probe.feetItem)) {
                            wornFeet = armor;
                        }
                    } else if (biped && !probe.hasFeetClone && playable && !item.wornLocked && !isDD
                        && (probe.feetItem == armor || probe.feetItem == nullptr)) {
                        brokenWornFeet = armor;
                    }
                }
                if (missingHead && !headCovered && armor->HasPartOf(Slot::kHead) && biped) {
                    const auto& headObj = biped->objects[RE::BIPED_OBJECTS::kHead];
                    if (headObj.item == armor) {
                        RE::NiAVObject* helmetClone = headObj.partClone ? headObj.partClone.get()
                            : FindActiveCloneForAddonInBiped(biped, RE::BIPED_OBJECTS::kHead, headObj.item, headObj.addon, headObj.part, true);
                        if (helmetClone && helmetClone->parent
                            && (probe.legitInvisible || !NPCFix::ActorAccess::IsNodeCulled(helmetClone))) {
                            headCovered = true;
                        }
                    }
                }
            }

            result.headCovered = headCovered;
            result.modularOutfitDetected = config.respectModularOutfits
                && ((wornModularChest && (wornModularPelvis || pelvisLockedByDD))
                    || (wornModularPelvis && chestLockedByDD));

            if (missingHead && !headCovered && allowModels) {
                result.refreshMask |= FixPolicy::RefreshReason::MissingFace;
            }

            const auto activeOutfit = ActiveOutfitForActor(actor, base);

            const auto findInventoryEntry = [&](const RE::TESObjectARMO* target) -> const ArmorInventoryItem* {
                for (const auto& item : inventory) {
                    if (item.armor == target) return &item;
                }
                return nullptr;
            };
            const auto needsMixedCopyUnlock = [&](RE::TESObjectARMO* target) -> bool {
                if (!allowClearLocked || dead || probe.sleeping || !target || !NPCFix::ActorAccess::IsPlayable(target)) return false;
                const auto* entry = findInventoryEntry(target);
                return entry && entry->blockedCount > 0;
            };

            auto pickInventoryArmor = [&](Slot slot, RE::TESObjectARMO* preferred, RE::BGSOutfit* outfit, bool requirePlayableWhenNoPreferred = false, bool requireExactSex = false, std::uint32_t forbiddenSlotMask = 0u, bool allowNonPlayable = true) -> RE::TESObjectARMO* {
                RE::TESObjectARMO* bestOutfitMatch{};
                RE::TESObjectARMO* bestPlayable{};
                RE::TESObjectARMO* bestAny{};

                for (const auto& item : inventory) {
                    const auto armor = item.armor;
                    if (!armor || item.worn || !item.HasEquipableInstance()) continue;
                    if (slot != Slot::kBody && armor->HasPartOf(Slot::kBody)) continue;
                    if (forbiddenSlotMask != 0u && (NPCFix::ActorAccess::GetSlotMaskValue(armor) & forbiddenSlotMask) != 0u) continue;
                    if (config.protectDeviousDevices && IsDeviousDeviceArmor(armor)) continue;
                    if (!UsableArmorForSlot(actor, armor, slot, allowNonPlayable, requireExactSex)) continue;

                    if (preferred && armor == preferred) {
                        return armor;
                    }
                    if (outfit && OutfitContainsArmor(outfit, armor) && IsBetterFallbackArmor(armor, bestOutfitMatch)) {
                        bestOutfitMatch = armor;
                    }
                    if (NPCFix::ActorAccess::IsPlayable(armor) && IsBetterFallbackArmor(armor, bestPlayable)) {
                        bestPlayable = armor;
                    }
                    if (IsBetterFallbackArmor(armor, bestAny)) {
                        bestAny = armor;
                    }
                }
                if (bestOutfitMatch) return bestOutfitMatch;
                if (bestPlayable) return bestPlayable;
                return requirePlayableWhenNoPreferred ? nullptr : bestAny;
            };

            // Recover from leftover ExtraCannotWear (abPreventEquip=true) left on unworn playable non-DD
            // clothing by interrupted strip/scene scripts when the actor is no longer protected.
            auto pickLockedInventoryArmor = [&](Slot slot, RE::TESObjectARMO* preferred, RE::BGSOutfit* outfit, bool requireExactSex = false, std::uint32_t forbiddenSlotMask = 0u) -> RE::TESObjectARMO* {
                if (!allowClearLocked || dead || probe.sleeping) return nullptr;
                RE::TESObjectARMO* bestOutfitMatch{};
                RE::TESObjectARMO* bestPlayable{};

                for (const auto& item : inventory) {
                    const auto armor = item.armor;
                    if (!armor || item.count <= 0 || item.worn || item.HasEquipableInstance()) continue;
                    if (slot != Slot::kBody && armor->HasPartOf(Slot::kBody)) continue;
                    if (forbiddenSlotMask != 0u && (NPCFix::ActorAccess::GetSlotMaskValue(armor) & forbiddenSlotMask) != 0u) continue;
                    if (!NPCFix::ActorAccess::IsPlayable(armor)) continue;
                    if (config.protectDeviousDevices && IsDeviousDeviceArmor(armor)) continue;
                    if (!UsableArmorForSlot(actor, armor, slot, false, requireExactSex)) continue;

                    if (preferred && armor == preferred) {
                        return armor;
                    }
                    if (outfit && OutfitContainsArmor(outfit, armor) && IsBetterFallbackArmor(armor, bestOutfitMatch)) {
                        bestOutfitMatch = armor;
                    }
                    if (IsBetterFallbackArmor(armor, bestPlayable)) {
                        bestPlayable = armor;
                    }
                }
                return bestOutfitMatch ? bestOutfitMatch : bestPlayable;
            };

            if (brokenWornBody && !wornBody && allowModels) {
                result.unequipBrokenBodyTask = {brokenWornBody, false, false, true};
                result.refreshMask |= FixPolicy::RefreshReason::MissingBodyClone;
            }
            if (brokenWornHands && !wornHands && allowModels) {
                result.unequipBrokenHandsTask = {brokenWornHands, false, false, true};
                result.refreshMask |= FixPolicy::RefreshReason::MissingPartClone;
            }
            if (brokenWornFeet && !wornFeet && allowModels) {
                result.unequipBrokenFeetTask = {brokenWornFeet, false, false, true};
                result.refreshMask |= FixPolicy::RefreshReason::MissingPartClone;
            }

            const auto isInvSlotBlocked = [&](Slot s) {
                const auto bit = static_cast<std::uint32_t>(s);
                return ((wornNonPlayableSlotMask | ddWornSlotMask) & bit) != 0u;
            };
            const bool chest46Blocked = isInvSlotBlocked(kModChestPrimarySlot);
            const bool chest56Blocked = isInvSlotBlocked(kModChestSecondarySlot);
            const bool pelvis49Blocked = isInvSlotBlocked(kModPelvisPrimarySlot);
            const bool pelvis52Blocked = isInvSlotBlocked(kModPelvisSecondarySlot);
            result.pelvis49Blocked = pelvis49Blocked;
            result.pelvis52Blocked = pelvis52Blocked;

            const std::uint8_t activeOutfitMask = GetOutfitSlotMask(activeOutfit);
            const std::uint8_t combinedOutfitMask = activeOutfitMask
                | ((activeOutfit != base->defaultOutfit) ? GetOutfitSlotMask(base->defaultOutfit) : 0u);

            auto resolveModularSlot = [&](
                Slot primary,
                Slot secondary,
                std::uint8_t outfitMaskBit,
                bool hasUnwornInInv,
                bool allowInventory,
                bool allowSpawnFromOutfit,
                bool skipPrimarySlot = false,
                bool skipSecondarySlot = false,
                bool onlyIfOutfitDefinesSlot = false,
                std::uint32_t extraForbiddenMask = 0u) -> EquipTask {
                if (skipPrimarySlot && skipSecondarySlot) return {};
                const bool outfitHasSlot = (combinedOutfitMask & outfitMaskBit) != 0u;
                const bool canUseInv = allowInventory && hasUnwornInInv;
                if (!canUseInv && (!allowSpawnFromOutfit || !outfitHasSlot)) return {};
                if (onlyIfOutfitDefinesSlot && !outfitHasSlot) return {};

                std::uint32_t forbiddenMask = ddWornSlotMask | wornNonPlayableSlotMask | extraForbiddenMask;
                if (skipPrimarySlot) forbiddenMask |= static_cast<std::uint32_t>(primary);
                if (skipSecondarySlot) forbiddenMask |= static_cast<std::uint32_t>(secondary);

                ResolvedOutfitChoice pref{};
                Slot chosenSlot = primary;
                if (outfitHasSlot) {
                    if (!skipPrimarySlot) {
                        if ((activeOutfitMask & outfitMaskBit) != 0u) {
                            pref = OutfitArmorForSlot(actor, activeOutfit, primary, true, forbiddenMask, false);
                        }
                        if (!pref.armor && activeOutfit != base->defaultOutfit) {
                            pref = OutfitArmorForSlot(actor, base->defaultOutfit, primary, true, forbiddenMask, false);
                        }
                    }
                    if (!pref.armor && !skipSecondarySlot) {
                        if ((activeOutfitMask & outfitMaskBit) != 0u) {
                            pref = OutfitArmorForSlot(actor, activeOutfit, secondary, true, forbiddenMask, false);
                        }
                        if (!pref.armor && activeOutfit != base->defaultOutfit) {
                            pref = OutfitArmorForSlot(actor, base->defaultOutfit, secondary, true, forbiddenMask, false);
                        }
                        chosenSlot = secondary;
                    }
                }
                if (onlyIfOutfitDefinesSlot && !pref.armor) return {};
                if (canUseInv) {
                    if (!skipPrimarySlot) {
                        if (auto* invPrimary = pickInventoryArmor(primary, chosenSlot == primary ? pref.armor : nullptr, activeOutfit, true, true, forbiddenMask, false)) {
                            return {invPrimary, false, false, false, needsMixedCopyUnlock(invPrimary)};
                        }
                    }
                    if (!skipSecondarySlot) {
                        if (auto* invSecondary = pickInventoryArmor(secondary, chosenSlot == secondary ? pref.armor : nullptr, activeOutfit, true, true, forbiddenMask, false)) {
                            return {invSecondary, false, false, false, needsMixedCopyUnlock(invSecondary)};
                        }
                    }
                    if (!skipPrimarySlot) {
                        if (auto* lockedPrimary = pickLockedInventoryArmor(primary, chosenSlot == primary ? pref.armor : nullptr, activeOutfit, true, forbiddenMask)) {
                            return {lockedPrimary, false, false, false, true};
                        }
                    }
                    if (!skipSecondarySlot) {
                        if (auto* lockedSecondary = pickLockedInventoryArmor(secondary, chosenSlot == secondary ? pref.armor : nullptr, activeOutfit, true, forbiddenMask)) {
                            return {lockedSecondary, false, false, false, true};
                        }
                    }
                }
                if (allowSpawnFromOutfit && pref.armor && pref.guaranteed) {
                    const auto* found = findInventoryEntry(pref.armor);
                    const bool hasBlockedOnly = found && found->count > 0 && !found->HasEquipableInstance();
                    if (!hasBlockedOnly) {
                        return {pref.armor, !found || found->count <= 0, false, false, false};
                    }
                }
                return {};
            };

            // 1. Body clothing check & inventory/biped desync detection
            if (fixClothing && !result.modularOutfitDetected) {
                if (!wornBody) {
                    result.snapshot.naked = true;
                    // If the NPC is already wearing one half of a modular 2-piece outfit (e.g. TAWOBA Slot 46/56 top
                    // or Slot 49/52 bottom), restore the missing modular half first instead of covering it with Slot-32 armor.
                    bool restoredPartialModular = false;
                    std::uint32_t wornAccessorySlotMask = 0u;
                    if (wornHands) wornAccessorySlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(wornHands);
                    if (wornFeet) wornAccessorySlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(wornFeet);

                    if (config.respectModularOutfits && (wornModularChest || wornModularPelvis)) {
                        std::uint32_t partialModMask = wornAccessorySlotMask;
                        if (wornModularChestArmor) partialModMask |= NPCFix::ActorAccess::GetSlotMaskValue(wornModularChestArmor);
                        if (wornModularPelvisArmor) partialModMask |= NPCFix::ActorAccess::GetSlotMaskValue(wornModularPelvisArmor);
                        if (!wornModularChest && !chestLockedByDD) {
                            result.modularChestTask = resolveModularSlot(
                                kModChestPrimarySlot, kModChestSecondarySlot, kOutfitHasModChest, hasUnwornModularChest, true, true,
                                chest46Blocked, chest56Blocked, false, partialModMask);
                            if (result.modularChestTask.armor) {
                                partialModMask |= NPCFix::ActorAccess::GetSlotMaskValue(result.modularChestTask.armor);
                            }
                        }
                        const bool chosenChestCoversPelvis = result.modularChestTask.armor
                            && (result.modularChestTask.armor->HasPartOf(kModPelvisPrimarySlot) || result.modularChestTask.armor->HasPartOf(kModPelvisSecondarySlot));
                        if (!wornModularPelvis && !pelvisLockedByDD && !chosenChestCoversPelvis) {
                            result.modularPelvisTask = resolveModularSlot(
                                kModPelvisSecondarySlot, kModPelvisPrimarySlot, kOutfitHasModPelvis, hasUnwornModularPelvis, true, true,
                                pelvis52Blocked, pelvis49Blocked, false, partialModMask);
                        }
                        restoredPartialModular = result.modularChestTask.Any() || result.modularPelvisTask.Any();
                    }

                    if (!restoredPartialModular) {
                        const std::uint32_t bodyForbiddenMask = ddWornSlotMask;
                        auto preferredChoice = OutfitArmorForSlot(actor, activeOutfit, Slot::kBody, false, bodyForbiddenMask);
                        if (!preferredChoice.armor && activeOutfit != base->defaultOutfit) {
                            preferredChoice = OutfitArmorForSlot(actor, base->defaultOutfit, Slot::kBody, false, bodyForbiddenMask);
                        }
                        if (auto* invArmor = pickInventoryArmor(Slot::kBody, preferredChoice.armor, activeOutfit, false, false, bodyForbiddenMask)) {
                            result.bodyTask = {invArmor, false, false, false, needsMixedCopyUnlock(invArmor)};
                        } else if (auto* lockedArmor = pickLockedInventoryArmor(Slot::kBody, preferredChoice.armor, activeOutfit, false, bodyForbiddenMask)) {
                            result.bodyTask = {lockedArmor, false, false, false, true};
                        } else if (preferredChoice.armor) {
                            const auto* found = findInventoryEntry(preferredChoice.armor);
                            const bool hasBlockedOnly = found && found->count > 0 && !found->HasEquipableInstance();
                            if (!hasBlockedOnly) {
                                const bool needAdd = !found || found->count <= 0;
                                result.bodyTask = {preferredChoice.armor, needAdd, false, false, false};
                            }
                        } else if (config.respectModularOutfits) {
                            // Fallback for completely stripped modular-outfit NPCs (no Slot-32 armor):
                            // restore missing chest (46/56) and pelvis (49/52) pieces from inventory or outfit.
                            std::uint32_t strippedModMask = wornAccessorySlotMask;
                            if (!wornModularChest && !chestLockedByDD) {
                                result.modularChestTask = resolveModularSlot(
                                    kModChestPrimarySlot, kModChestSecondarySlot, kOutfitHasModChest, hasUnwornModularChest, true, true,
                                    chest46Blocked, chest56Blocked, false, strippedModMask);
                                if (result.modularChestTask.armor) {
                                    strippedModMask |= NPCFix::ActorAccess::GetSlotMaskValue(result.modularChestTask.armor);
                                }
                            }
                            const bool strippedChestCoversPelvis = result.modularChestTask.armor
                                && (result.modularChestTask.armor->HasPartOf(kModPelvisPrimarySlot) || result.modularChestTask.armor->HasPartOf(kModPelvisSecondarySlot));
                            if (!wornModularPelvis && !pelvisLockedByDD && !strippedChestCoversPelvis) {
                                result.modularPelvisTask = resolveModularSlot(
                                    kModPelvisSecondarySlot, kModPelvisPrimarySlot, kOutfitHasModPelvis, hasUnwornModularPelvis, true, true,
                                    pelvis52Blocked, pelvis49Blocked, false, strippedModMask);
                            }
                        }
                    }
                } else if (biped) {
                    const auto& bodyObj = biped->objects[RE::BIPED_OBJECTS::kBody];
                    if (bodyObj.item != wornBody) {
                        result.bodyTask = {wornBody, false, true, false};
                        result.refreshMask |= FixPolicy::RefreshReason::BipedDesync;
                    }
                }
            }

            // 2. Hands & feet restoration (skip if effective body/hands armor occupies the slot or bondage locks hands).
            // Accumulate all occupied slot bits across worn/planned body, modular, and DD pieces so equipping
            // a secondary piece can never share an auxiliary slot and unequip an already-chosen primary piece.
            const auto effectiveBody = wornBody ? wornBody : result.bodyTask.armor;
            const auto effectiveModChest = wornModularChestArmor ? wornModularChestArmor : result.modularChestTask.armor;
            const auto effectiveModPelvis = wornModularPelvisArmor ? wornModularPelvisArmor : result.modularPelvisTask.armor;
            std::uint32_t occupiedSlotMask = ddWornSlotMask;
            if (effectiveBody) occupiedSlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(effectiveBody);
            if (effectiveModChest) occupiedSlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(effectiveModChest);
            if (effectiveModPelvis) occupiedSlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(effectiveModPelvis);
            if (wornHands) occupiedSlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(wornHands);
            if (wornFeet) occupiedSlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(wornFeet);

            const bool bodyCoversHands = effectiveBody && effectiveBody->HasPartOf(Slot::kHands);
            const bool bodyCoversFeet = effectiveBody && effectiveBody->HasPartOf(Slot::kFeet);
            result.bodyCoversHands = bodyCoversHands;
            result.bodyCoversFeet = bodyCoversFeet;
            const bool effectiveModularNoBody = !effectiveBody
                && (result.modularOutfitDetected || wornModularChest || wornModularPelvis
                    || result.modularChestTask.Any() || result.modularPelvisTask.Any());
            const bool isClothedFollower = (wornBody != nullptr || result.modularOutfitDetected || wornModularChest || wornModularPelvis) && result.follower;
            const bool allowSpawnOutfitAccessories = !effectiveModularNoBody
                && (!wornBody || OutfitContainsArmor(activeOutfit, effectiveBody));

            // 1b. Modular pelvis / bikini-bottom restoration (Slot 52 / Slot 49) for Slot-32 bikini tops
            // (e.g. TAWOBA, TEWOBA, Stormcloak Bikini Armor) and symmetric biped desync recovery on worn modular pieces.
            auto modularSlotDesynced = [&](RE::TESObjectARMO* wornModArmor, std::size_t idx, Slot slot) {
                if (!biped || !wornModArmor || idx >= RE::BIPED_OBJECTS::kTotal || !wornModArmor->HasPartOf(slot)) return false;
                const auto& obj = biped->objects[idx];
                if (obj.item == nullptr) return true;
                if (obj.item == wornModArmor) {
                    const bool hasClone = (obj.partClone != nullptr)
                        || HasActiveCloneForAddonInBiped(biped, static_cast<RE::BIPED_OBJECTS::BIPED_OBJECT>(idx), obj.item, obj.addon, obj.part, true);
                    return !hasClone && ArmorHasModelForSlot(actor, wornModArmor, slot, true);
                }
                return false;
            };

            if (fixClothing && config.respectModularOutfits && !dead && wornModularChestArmor && !result.modularChestTask.Any()
                && biped && !probe.hasValidChestClone && !chestLockedByDD) {
                if (modularSlotDesynced(wornModularChestArmor, kModChestPrimaryIndex, kModChestPrimarySlot)
                    || modularSlotDesynced(wornModularChestArmor, kModChestSecondaryIndex, kModChestSecondarySlot)) {
                    result.modularChestTask = {wornModularChestArmor, false, true, false, false};
                    result.refreshMask |= FixPolicy::RefreshReason::BipedDesync;
                }
            }

            const bool bodyCoversPelvis = effectiveBody
                && (effectiveBody->HasPartOf(kModPelvisPrimarySlot) || effectiveBody->HasPartOf(kModPelvisSecondarySlot));
            const bool chestCoversPelvis = effectiveModChest
                && (effectiveModChest->HasPartOf(kModPelvisPrimarySlot) || effectiveModChest->HasPartOf(kModPelvisSecondarySlot));
            if (fixClothing && config.respectModularOutfits && !dead && !bodyCoversPelvis && !pelvisLockedByDD && !result.modularPelvisTask.Any()) {
                if (!wornModularPelvis && !chestCoversPelvis) {
                    const bool allowUnmatchedInvPelvis = (!probe.sleeping && !isClothedFollower) || wornModularChest || diagnostic;
                    result.modularPelvisTask = resolveModularSlot(
                        kModPelvisSecondarySlot,
                        kModPelvisPrimarySlot,
                        kOutfitHasModPelvis,
                        hasUnwornModularPelvis,
                        true,
                        allowSpawnOutfitAccessories,
                        pelvis52Blocked,
                        pelvis49Blocked,
                        !allowUnmatchedInvPelvis,
                        occupiedSlotMask);
                    if (result.modularPelvisTask.armor) {
                        occupiedSlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(result.modularPelvisTask.armor);
                    }
                } else if (wornPelvis49 && !wornPelvis52 && !chestCoversPelvis && !pelvis52Blocked && hasUnwornPelvis52) {
                    // TAWOBA / TEWOBA / Bikini armors often pair a Slot-49 tasset/belt with a Slot-52 bikini bottom:
                    // restore the missing Slot-52 bottom from inventory without disturbing the worn Slot-49 piece.
                    const bool allowUnmatchedInvPelvis = (!probe.sleeping && !isClothedFollower) || wornModularChest || diagnostic;
                    result.modularPelvisTask = resolveModularSlot(
                        kModPelvisSecondarySlot,
                        kModPelvisPrimarySlot,
                        kOutfitHasModPelvis,
                        hasUnwornPelvis52,
                        true,
                        false,
                        false,
                        true,
                        !allowUnmatchedInvPelvis,
                        occupiedSlotMask);
                    if (result.modularPelvisTask.armor) {
                        occupiedSlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(result.modularPelvisTask.armor);
                    }
                } else if (wornModularPelvisArmor && wornModularPelvisArmor != result.modularChestTask.armor && biped && !probe.hasValidPelvisClone) {
                    if (modularSlotDesynced(wornModularPelvisArmor, kModPelvisSecondaryIndex, kModPelvisSecondarySlot)
                        || modularSlotDesynced(wornModularPelvisArmor, kModPelvisPrimaryIndex, kModPelvisPrimarySlot)) {
                        result.modularPelvisTask = {wornModularPelvisArmor, false, true, false, false};
                        result.refreshMask |= FixPolicy::RefreshReason::BipedDesync;
                    }
                }
            }
            if (result.modularChestTask.Any() || result.modularPelvisTask.Any()) {
                result.snapshot.naked = true;
            }

            const bool handsSlotAlreadyOccupied = !wornHands && ((occupiedSlotMask & static_cast<std::uint32_t>(Slot::kHands)) != 0u);
            if (fixHandsAndFeet && !bodyCoversHands && !handsLockedByBondage && !handsSlotAlreadyOccupied) {
                if (!wornHands) {
                    const bool outfitMayHaveHands = (activeOutfitMask & kOutfitHasHands) != 0u;
                    const auto preferredHands = outfitMayHaveHands
                        ? OutfitArmorForSlot(actor, activeOutfit, Slot::kHands, false, occupiedSlotMask)
                        : ResolvedOutfitChoice{};
                    const bool checkInvHands = (hasUnwornHands && ((!probe.sleeping && !isClothedFollower) || preferredHands.armor != nullptr))
                        || (preferredHands.armor != nullptr && allowSpawnOutfitAccessories && preferredHands.guaranteed);
                    if (checkInvHands) {
                        if (auto* invHands = pickInventoryArmor(Slot::kHands, preferredHands.armor, activeOutfit, true, false, occupiedSlotMask)) {
                            result.snapshot.missingHands = true;
                            result.handsTask = {invHands, false, false, false, needsMixedCopyUnlock(invHands)};
                        } else if (auto* lockedHands = pickLockedInventoryArmor(Slot::kHands, preferredHands.armor, activeOutfit, false, occupiedSlotMask)) {
                            result.snapshot.missingHands = true;
                            result.handsTask = {lockedHands, false, false, false, true};
                        } else if (preferredHands.armor && allowSpawnOutfitAccessories && preferredHands.guaranteed) {
                            const auto* found = findInventoryEntry(preferredHands.armor);
                            const bool hasBlockedOnly = found && found->count > 0 && !found->HasEquipableInstance();
                            if (!hasBlockedOnly) {
                                const bool needAdd = !found || found->count <= 0;
                                result.snapshot.missingHands = true;
                                result.handsTask = {preferredHands.armor, needAdd, false, false};
                            }
                        }
                    }
                } else if (biped) {
                    const auto& handsObj = biped->objects[RE::BIPED_OBJECTS::kHands];
                    if (handsObj.item != wornHands) {
                        result.handsTask = {wornHands, false, true, false};
                        result.refreshMask |= FixPolicy::RefreshReason::BipedDesync;
                    }
                }
            }

            const auto effectiveHands = wornHands ? wornHands : result.handsTask.armor;
            if (effectiveHands) occupiedSlotMask |= NPCFix::ActorAccess::GetSlotMaskValue(effectiveHands);
            const bool handsCoversFeet = effectiveHands && effectiveHands->HasPartOf(Slot::kFeet);
            const bool feetSlotAlreadyOccupied = !wornFeet && ((occupiedSlotMask & static_cast<std::uint32_t>(Slot::kFeet)) != 0u);

            if (fixHandsAndFeet && !bodyCoversFeet && !handsCoversFeet && !feetSlotAlreadyOccupied) {
                if (!wornFeet) {
                    const bool outfitMayHaveFeet = (activeOutfitMask & kOutfitHasFeet) != 0u;
                    const auto preferredFeet = outfitMayHaveFeet
                        ? OutfitArmorForSlot(actor, activeOutfit, Slot::kFeet, false, occupiedSlotMask)
                        : ResolvedOutfitChoice{};
                    const bool checkInvFeet = (hasUnwornFeet && ((!probe.sleeping && !isClothedFollower) || preferredFeet.armor != nullptr))
                        || (preferredFeet.armor != nullptr && allowSpawnOutfitAccessories && preferredFeet.guaranteed);
                    if (checkInvFeet) {
                        if (auto* invFeet = pickInventoryArmor(Slot::kFeet, preferredFeet.armor, activeOutfit, true, false, occupiedSlotMask)) {
                            result.snapshot.missingFeet = true;
                            result.feetTask = {invFeet, false, false, false, needsMixedCopyUnlock(invFeet)};
                        } else if (auto* lockedFeet = pickLockedInventoryArmor(Slot::kFeet, preferredFeet.armor, activeOutfit, false, occupiedSlotMask)) {
                            result.snapshot.missingFeet = true;
                            result.feetTask = {lockedFeet, false, false, false, true};
                        } else if (preferredFeet.armor && allowSpawnOutfitAccessories && preferredFeet.guaranteed) {
                            const auto* found = findInventoryEntry(preferredFeet.armor);
                            const bool hasBlockedOnly = found && found->count > 0 && !found->HasEquipableInstance();
                            if (!hasBlockedOnly) {
                                const bool needAdd = !found || found->count <= 0;
                                result.snapshot.missingFeet = true;
                                result.feetTask = {preferredFeet.armor, needAdd, false, false};
                            }
                        }
                    }
                } else if (biped) {
                    const auto& feetObj = biped->objects[RE::BIPED_OBJECTS::kFeet];
                    if (feetObj.item != wornFeet) {
                        result.feetTask = {wornFeet, false, true, false};
                        result.refreshMask |= FixPolicy::RefreshReason::BipedDesync;
                    }
                }
            }

            result.snapshot.refreshMask = result.refreshMask;
            if (actorKey != 0) {
                if (!result.needsAction()) {
                    if (cleanInventoryCache.size() > 2048) cleanInventoryCache.clear();
                    cleanInventoryCache.insert_or_assign(actorKey, CleanInventoryEntry{cleanSig, Now()});
                } else {
                    cleanInventoryCache.erase(actorKey);
                }
            }
            return result;
        }

        void QueueActorFromInspection(
            RE::Actor* actor,
            const RE::ActorHandle& handle,
            double now,
            bool force,
            const Inspection& state,
            bool containerEvent = false)
        {
            const auto key = handle.native_handle();
            if (!state.needsAction()) return;
            if (repairs.CoalesceInFlight(key, handle, force)) {
                if (force || config.verboseLogging) {
                    logger::info("NPC {:08X}: repair verification in-flight; coalesced request", actor->GetFormID());
                }
                return;
            }
            const bool zeroAlphaOnly = (state.refreshMask == FixPolicy::RefreshReason::ZeroAlpha) && !state.hasEquipTask();
            const double delay = force ? 0.25 : ((containerEvent || zeroAlphaOnly) ? 1.5 : 0.5);
            if (queue.Add(key, handle, now, force, config.cooldown, delay) && config.verboseLogging) {
                logger::info("NPC {:08X}: queued after detection; model={} ({}, slots={}), body={}, hands={}, feet={}, unequipBroken={}/{}/{}, usedInventory={}",
                    actor->GetFormID(),
                    state.refresh(),
                    FixPolicy::RefreshReason::Describe(state.refreshMask),
                    DescribeBrokenPartMask(state.snapshot.brokenPartMask),
                    state.bodyTask.Any() || state.modularChestTask.Any() || state.modularPelvisTask.Any(),
                    state.handsTask.Any(),
                    state.feetTask.Any(),
                    state.unequipBrokenBodyTask.Any(),
                    state.unequipBrokenHandsTask.Any(),
                    state.unequipBrokenFeetTask.Any(),
                    state.usedInventory);
            }
        }
        void QueueActor(RE::Actor* actor, const RE::ActorHandle& handle, double now, bool force, bool containerEvent = false)
        {
            const auto key = handle.native_handle();
            if (!actor || !handle) return;
            if (containerEvent || force) {
                cleanInventoryCache.erase(key);
            }
            if (repairs.CoalesceInFlight(key, handle, force)) {
                if (force || config.verboseLogging) {
                    logger::info("NPC {:08X}: repair verification in-flight; coalesced request", actor->GetFormID());
                }
                return;
            }
            if (queue.Contains(key)) {
                queue.Add(key, handle, now, force, config.cooldown, force ? 0.25 : (containerEvent ? 1.5 : 0.5));
                if (force) logger::info("NPC {:08X}: repair already pending; merged request", actor->GetFormID());
                return;
            }
            if (now < readyAt) return;
            if (const auto reason = ProtectionReason(actor, now)) {
                if (force && (config.verboseLogging || (std::string_view(reason) != "deleted/disabled reference"
                    && std::string_view(reason) != "non-humanoid actor"))) {
                    logger::info("NPC {:08X}: manual scan skipped: {}", actor->GetFormID(), reason);
                }
                return;
            }
            std::optional<Inspection> preInspected;
            if (repairs.IsInBackoff(key, now)) {
                if (force) {
                    repairs.ClearRetryTimer(key);
                } else {
                    const auto failureState = repairs.GetFailureState(key);
                    if (!containerEvent && failureState) {
                        const auto quick = ProbeActorState(actor).snapshot;
                        const bool quickChanged = quick.dead != failureState->lastSnapshot.dead
                            || quick.hasRoot != failureState->lastSnapshot.hasRoot
                            || quick.missingFace != failureState->lastSnapshot.missingFace
                            || quick.hasBodyArmor != failureState->lastSnapshot.hasBodyArmor
                            || quick.hasBodyClone != failureState->lastSnapshot.hasBodyClone
                            || quick.bodyItemForm != failureState->lastSnapshot.bodyItemForm
                            || quick.handsItemForm != failureState->lastSnapshot.handsItemForm
                            || quick.feetItemForm != failureState->lastSnapshot.feetItemForm
                            || quick.brokenPartMask != failureState->lastSnapshot.brokenPartMask
                            || (quick.refreshMask & kProbeRefreshMask) != (failureState->lastSnapshot.refreshMask & kProbeRefreshMask);
                        if (!quickChanged) return;
                    }
                    preInspected = Inspect(actor, false, false, false, true);
                    if (!repairs.EvaluateStateChangeDuringBackoff(key, preInspected->snapshot)) {
                        return;
                    }
                    queue.ClearCooldown(key);
                    if (config.logFixes || config.verboseLogging) {
                        logger::info("NPC {:08X}: state changed ({}) during retry backoff; checking immediately",
                            actor->GetFormID(), preInspected->snapshot.Describe());
                    }
                }
            }
            if (!queue.CanAdd(key, now, force, config.cooldown)) {
                if (force) logger::info("NPC {:08X}: repair already pending", actor->GetFormID());
                return;
            }
            const auto start = Now();
            const bool allowClearLocked = force || repairs.GetFailureCount(key) == 0;
            const auto state = preInspected ? *preInspected : Inspect(actor, force, force, !force && !containerEvent, allowClearLocked);
            const auto elapsed = Now() - start;
            if (elapsed >= kSlowWorkSeconds) {
                logger::info("NPC {:08X}: slow discovery inspection {:.1f} ms", actor->GetFormID(), elapsed * 1000);
            }
            if (force) {
                logger::info("NPC {:08X}: manual inspection: state={}, alpha={:.2f}, sleep={}, furn={}, follower={}, bodyCoversH/F={}/{}, headCovered={}, modular={}, biped49/52={:08X}/{:08X} (blk={}/{}), brokenSlots={}, refresh={} ({}), broken={:08X}/{:08X}/{:08X}, body={:08X} (add={}, desync={}, unlock={}), mod={:08X}/{:08X}, hands={:08X} (add={}, desync={}, unlock={}), feet={:08X} (add={}, desync={}, unlock={}), usedInventory={}",
                    actor->GetFormID(),
                    state.snapshot.Describe(),
                    state.alpha,
                    state.sleeping,
                    state.usingFurniture,
                    state.follower,
                    state.bodyCoversHands,
                    state.bodyCoversFeet,
                    state.headCovered,
                    state.modularOutfitDetected,
                    state.bipedPelvis49Form,
                    state.bipedPelvis52Form,
                    state.pelvis49Blocked,
                    state.pelvis52Blocked,
                    DescribeBrokenPartMask(state.snapshot.brokenPartMask),
                    state.refresh(),
                    FixPolicy::RefreshReason::Describe(state.refreshMask),
                    state.unequipBrokenBodyTask.armor ? state.unequipBrokenBodyTask.armor->GetFormID() : 0,
                    state.unequipBrokenHandsTask.armor ? state.unequipBrokenHandsTask.armor->GetFormID() : 0,
                    state.unequipBrokenFeetTask.armor ? state.unequipBrokenFeetTask.armor->GetFormID() : 0,
                    state.bodyTask.armor ? state.bodyTask.armor->GetFormID() : 0, state.bodyTask.addItem, state.bodyTask.reEquipDesync, state.bodyTask.clearCannotWear,
                    state.modularChestTask.armor ? state.modularChestTask.armor->GetFormID() : 0,
                    state.modularPelvisTask.armor ? state.modularPelvisTask.armor->GetFormID() : 0,
                    state.handsTask.armor ? state.handsTask.armor->GetFormID() : 0, state.handsTask.addItem, state.handsTask.reEquipDesync, state.handsTask.clearCannotWear,
                    state.feetTask.armor ? state.feetTask.armor->GetFormID() : 0, state.feetTask.addItem, state.feetTask.reEquipDesync, state.feetTask.clearCannotWear,
                    state.usedInventory);
            }
            QueueActorFromInspection(actor, handle, now, force, state, containerEvent);
            if (force) {
                if (auto log = spdlog::default_logger()) log->flush();
            }
        }
        void ScheduleHandle(std::uint32_t key, const RE::ActorHandle& handle, bool force, bool containerEvent = false)
        {
            if (!handle) return;
            if (containerEvent || force) {
                cleanInventoryCache.erase(key);
            }
            if (repairs.CoalesceInFlight(key, handle, force)) {
                return;
            }
            checks.Add(key, handle, force, containerEvent);
        }
        void ScheduleActor(RE::Actor* actor, bool force, bool containerEvent = false)
        {
            if (actor && !actor->IsPlayerRef()) {
                const auto handle = actor->GetHandle();
                if (handle) ScheduleHandle(handle.native_handle(), handle, force, containerEvent);
            }
        }
        bool IsTrackedClothingArmor(RE::FormID baseID)
        {
            if (!baseID) return false;
            const auto baseForm = RE::TESForm::LookupByID(baseID);
            const auto armor = baseForm ? baseForm->As<RE::TESObjectARMO>() : nullptr;
            if (!armor) return false;
            if (armor->HasPartOf(Slot::kBody) || armor->HasPartOf(Slot::kHands)
                || armor->HasPartOf(Slot::kFeet) || armor->HasPartOf(Slot::kHead)) return true;
            if (config.respectModularOutfits && (IsModularChestArmor(armor) || IsModularPelvisArmor(armor))) return true;
            return config.protectDeviousDevices && IsDeviousDeviceArmor(armor);
        }
        void DrainSceneEvents(FixPolicy::Session::Token epoch, double now)
        {
            static std::vector<EventInbox::SceneEvent> batch;
            batch.clear();
            {
                std::scoped_lock lock(inbox.mutex);
                if (inbox.scene.empty()) return;
                batch.swap(inbox.scene);
            }
            for (const auto& ev : batch) {
                if (ev.epoch == epoch) {
                    scenes.Event(ev.name, ev.arg, ev.number, now);
                }
            }
        }
        void DrainActorEvents(FixPolicy::Session::Token epoch, double now, double deadline)
        {
            static std::vector<EventInbox::LoadedEvent> loadedBatch;
            static std::vector<EventInbox::ContainerEvent> containerBatch;
            static std::vector<EventInbox::EquipEvent> equipBatch;
            loadedBatch.clear();
            containerBatch.clear();
            equipBatch.clear();
            {
                std::scoped_lock lock(inbox.mutex);
                loadedBatch.swap(inbox.loaded);
                containerBatch.swap(inbox.container);
                equipBatch.swap(inbox.equip);
            }
            for (const auto& ev : loadedBatch) {
                if (ev.epoch != epoch || pendingLoadedRaw.size() >= kMaxLoadedInboxEntries) continue;
                if (!pendingLoadedRaw.empty() && pendingLoadedRaw.back().formID == ev.formID) continue;
                pendingLoadedRaw.push_back(ev);
            }
            for (const auto& ev : containerBatch) {
                if (ev.epoch == epoch && pendingContainerEvents.size() < kMaxInboxEntries) {
                    pendingContainerEvents.push_back(ev);
                }
            }
            for (const auto& ev : equipBatch) {
                if (ev.epoch == epoch && pendingEquipEvents.size() < kMaxInboxEntries) {
                    pendingEquipEvents.push_back(ev);
                }
            }

            // High-priority equip & container events first (budgeted against frame deadline).
            std::size_t processed = 0;
            while (!pendingEquipEvents.empty() && (processed < 16 || Now() < deadline)) {
                const auto ev = pendingEquipEvents.front();
                pendingEquipEvents.pop_front();
                ++processed;
                if (ev.epoch != epoch || !ev.actorID || ev.actorID == kPlayerRefFormID) continue;
                if (ev.baseObj && !IsTrackedClothingArmor(ev.baseObj)) continue;
                if (const auto actor = RE::TESForm::LookupByID<RE::Actor>(ev.actorID); actor && !actor->IsPlayerRef()) {
                    const auto handle = actor->GetHandle();
                    if (!handle) continue;
                    const auto key = handle.native_handle();
                    cleanInventoryCache.erase(key);
                    if (repairs.IsInFlight(key)) {
                        if (!ev.equipped) {
                            repairs.CoalesceInFlight(key, handle, false);
                        }
                        continue;
                    }
                    // On unequip always schedule a check; on equip only invalidate cache.
                    if (!ev.equipped) {
                        ScheduleHandle(key, handle, false, true);
                    }
                }
            }
            processed = 0;
            while (!pendingContainerEvents.empty() && (processed < 16 || Now() < deadline)) {
                const auto ev = pendingContainerEvents.front();
                pendingContainerEvents.pop_front();
                ++processed;
                if (ev.epoch != epoch) continue;
                if (ev.baseObj && !IsTrackedClothingArmor(ev.baseObj)) continue;
                if (ev.oldID && ev.oldID != kPlayerRefFormID) {
                    ScheduleActor(RE::TESForm::LookupByID<RE::Actor>(ev.oldID), false, true);
                }
                if (ev.newID && ev.newID != ev.oldID && ev.newID != kPlayerRefFormID) {
                    ScheduleActor(RE::TESForm::LookupByID<RE::Actor>(ev.newID), false, true);
                }
            }

            // Filter raw loaded FormIDs immediately so static clutter never stalls real NPCs behind a settle timer.
            std::size_t rawFiltered = 0;
            while (!pendingLoadedRaw.empty() && rawFiltered < kMaxLoadedDrainedPerFrame && Now() < deadline) {
                const auto ev = pendingLoadedRaw.front();
                pendingLoadedRaw.pop_front();
                ++rawFiltered;
                if (ev.epoch != epoch || !ev.formID || ev.formID == kPlayerRefFormID) continue;
                if (const auto actor = RE::TESForm::LookupByID<RE::Actor>(ev.formID); actor && !actor->IsPlayerRef()) {
                    if (const auto handle = actor->GetHandle()) {
                        const auto key = handle.native_handle();
                        cleanInventoryCache.erase(key);
                        // Erase any prior entry and append at tail so readyAt stays strictly monotonic (no head-of-line blocking).
                        for (auto it = pendingLoadedActors.begin(); it != pendingLoadedActors.end(); ++it) {
                            if (it->key == key) {
                                pendingLoadedActors.erase(it);
                                break;
                            }
                        }
                        if (pendingLoadedActors.size() < kMaxInboxEntries) {
                            pendingLoadedActors.push_back({key, handle, now + kLoadedSettleSeconds});
                        }
                    }
                }
            }

            // Drain settled loaded actors whose 3D/FaceGen grace window has elapsed.
            std::size_t settledCount = 0;
            while (!pendingLoadedActors.empty() && pendingLoadedActors.front().readyAt <= now
                && settledCount < 32 && Now() < deadline) {
                const auto item = pendingLoadedActors.front();
                pendingLoadedActors.pop_front();
                ++settledCount;
                ScheduleHandle(item.key, item.handle, false, false);
            }
        }

        struct RefCollector
        {
            RE::BSContainer::ForEachResult operator()(RE::TESObjectREFR* reference) const
            {
                if (!reference || reference->GetFormType() != RE::FormType::ActorCharacter || reference->IsPlayerRef()) {
                    return RE::BSContainer::ForEachResult::kContinue;
                }
                if (const auto actor = reference->As<RE::Actor>()) {
                    if (!actor->IsDead() && !IsInHighProcess(actor)) {
                        return RE::BSContainer::ForEachResult::kContinue;
                    }
                    const auto cell = actor->GetParentCell();
                    if (cell && cell->IsAttached()) {
                        if (const auto handle = actor->GetHandle(); handle && !discovery.HasSeen(handle.native_handle())) {
                            discovery.AcceptCellHandle(handle.native_handle(), handle);
                        }
                    }
                }
                return RE::BSContainer::ForEachResult::kContinue;
            }
            RE::BSContainer::ForEachResult operator()(RE::TESObjectREFR& reference) const
            {
                return (*this)(&reference);
            }
        };

        void StepDiscoveryPacket()
        {
            if (!discovery.IsActive()) return;
            const std::size_t packetBudget = std::max<unsigned>(config.maxScansPerFrame, 1u);
            using Stage = FixPolicy::IncrementalDiscovery<RE::ActorHandle>::Stage;
            switch (discovery.CurrentStage()) {
            case Stage::HighProcess:
                if (const auto processes = RE::ProcessLists::GetSingleton()) {
                    discovery.StepHighProcess(processes->highActorHandles, packetBudget, [](std::uint32_t id, RE::ActorHandle handle, bool forced) {
                        ScheduleHandle(id, handle, forced, false);
                    });
                } else {
                    const std::array<RE::ActorHandle, 0> empty{};
                    discovery.StepHighProcess(empty, packetBudget, [](std::uint32_t, RE::ActorHandle, bool) {});
                }
                break;
            case Stage::CollectCell: {
                discovery.BeginCellCollection();
                bool collected = false;
                if (const auto processes = RE::ProcessLists::GetSingleton()) {
                    collected = true;
                    if (discovery.IsForced() || config.fixCorpseModels || config.dressCorpses) {
                        for (const auto& handle : processes->middleHighActorHandles) {
                            if (!handle || discovery.HasSeen(handle.native_handle())) continue;
                            if (const auto actor = handle.get(); actor && !actor->IsPlayerRef()) {
                                if (!actor->IsDead()) continue;
                                const auto cell = actor->GetParentCell();
                                if (cell && cell->IsAttached()) {
                                    discovery.AcceptCellHandle(handle.native_handle(), handle);
                                }
                            }
                        }
                    }
                }
                if (discovery.IsForced() || config.fixCorpseModels || config.dressCorpses) {
                    if (const auto player = RE::PlayerCharacter::GetSingleton()) {
                        if (const auto cell = player->GetParentCell(); cell && cell->IsAttached()) {
                            collected = true;
                            RefCollector collector{};
                            cell->ForEachReference(collector);
                        }
                    }
                }
                discovery.FinishCellCollection(collected);
                if (!discovery.IsActive()) nextScan = Now() + config.scanInterval;
                break;
            }
            case Stage::DrainCell:
                discovery.StepCellActors(packetBudget, [](std::uint32_t id, RE::ActorHandle handle, bool forced) {
                    ScheduleHandle(id, handle, forced, false);
                });
                if (!discovery.IsActive()) nextScan = Now() + config.scanInterval;
                break;
            case Stage::Idle:
                break;
            }
        }

        bool ApplyDirectNodeFixes(RE::Actor* actor, std::uint32_t refreshMask, bool headCovered)
        {
            if (!actor || IsActorLegitimatelyInvisible(actor)) return false;
            bool touched = false;
            bool scaleTouched = false;
            if ((refreshMask & FixPolicy::RefreshReason::ZeroAlpha) != 0) {
                touched |= NPCFix::ActorAccess::ResetActorAlpha(actor);
            }
            const auto root = actor->Get3D();
            if (root) {
                touched |= NPCFix::ActorAccess::UncullNode(root);
                if (IsZeroScale(root)) {
                    float restoreScale = 1.0f;
                    if constexpr (requires { actor->GetScale(); }) {
                        const float refScale = actor->GetScale();
                        if (std::isfinite(refScale) && refScale > 0.1f && refScale <= 3.0f) {
                            restoreScale = refScale;
                        }
                    }
                    root->local.scale = restoreScale;
                    touched = true;
                    scaleTouched = true;
                }
                for (const auto& boneName : SkeletonRootNodeNames()) {
                    if (const auto skelNode = NPCFix::ActorAccess::FindChildByName(root, boneName)) {
                        touched |= NPCFix::ActorAccess::UncullNode(skelNode);
                        if (IsZeroScale(skelNode)) {
                            skelNode->local.scale = 1.0f;
                            touched = true;
                            scaleTouched = true;
                        }
                    }
                }
            }
            if (!actor->IsDead() && !headCovered) {
                if (const auto faceNode = actor->GetFaceNodeSkinned()) {
                    const bool ancestorScale = NPCFix::ActorAccess::RepairCollapsedAncestorBones(faceNode, root, kMinValidNodeScale);
                    touched |= ancestorScale;
                    scaleTouched |= ancestorScale;
                    touched |= NPCFix::ActorAccess::UncullAncestorNodes(faceNode, root);
                    const auto faceVis = NPCFix::ActorAccess::InspectSubtreeVisibility(faceNode, kMinValidNodeScale);
                    const bool fixFaceScale = IsZeroScale(faceNode) || faceVis.AllGeometriesZeroScale();
                    if (NPCFix::ActorAccess::IsNodeCulled(faceNode) || faceVis.AllGeometriesCulled() || fixFaceScale) {
                        const bool changed = NPCFix::ActorAccess::RepairSubtreeVisibility(faceNode, kMinValidNodeScale, fixFaceScale);
                        touched |= changed;
                        if (changed && fixFaceScale) scaleTouched = true;
                    }
                }
            }
            if (!actor->IsDead()) if (const auto biped = actor->GetBiped()) {
                for (const auto& check : kCheckedBipedSlots) {
                    if (check.objectIndex >= RE::BIPED_OBJECTS::kTotal) continue;
                    const auto& obj = biped->objects[check.objectIndex];
                    if (!obj.partClone) continue;
                    const bool ancestorScale = NPCFix::ActorAccess::RepairCollapsedAncestorBones(obj.partClone.get(), root, kMinValidNodeScale);
                    touched |= ancestorScale;
                    scaleTouched |= ancestorScale;
                    touched |= NPCFix::ActorAccess::UncullAncestorNodes(obj.partClone.get(), root);
                    const auto vis = NPCFix::ActorAccess::InspectSubtreeVisibility(obj.partClone.get(), kMinValidNodeScale);
                    const bool fixPartScale = IsZeroScale(obj.partClone.get()) || vis.AllGeometriesZeroScale();
                    if (NPCFix::ActorAccess::IsNodeCulled(obj.partClone.get()) || vis.AllGeometriesCulled() || fixPartScale) {
                        const bool changed = NPCFix::ActorAccess::RepairSubtreeVisibility(obj.partClone.get(), kMinValidNodeScale, fixPartScale);
                        touched |= changed;
                        if (changed && fixPartScale) scaleTouched = true;
                    }
                }
                if (config.respectModularOutfits && !actor->IsDead()) {
                    constexpr std::array<std::size_t, 4> kModularIndices{
                        kModChestPrimaryIndex, kModChestSecondaryIndex,
                        kModPelvisPrimaryIndex, kModPelvisSecondaryIndex
                    };
                    std::array<RE::NiAVObject*, 4> visitedClones{};
                    std::size_t visitedCount = 0;
                    for (const auto idx : kModularIndices) {
                        if (idx >= RE::BIPED_OBJECTS::kTotal) continue;
                        const auto& obj = biped->objects[idx];
                        if (!obj.item) continue;
                        auto* itemArmor = obj.item->As<RE::TESObjectARMO>();
                        if (!itemArmor || itemArmor->HasPartOf(Slot::kBody) || !NPCFix::ActorAccess::IsPlayable(itemArmor)) continue;
                        if (config.protectDeviousDevices && IsDeviousDeviceArmor(itemArmor)) continue;
                        auto* activeClone = obj.partClone ? obj.partClone.get()
                            : FindActiveCloneForAddonInBiped(biped, static_cast<RE::BIPED_OBJECTS::BIPED_OBJECT>(idx), obj.item, obj.addon, obj.part, true);
                        if (!activeClone) continue;
                        bool alreadyVisited = false;
                        for (std::size_t v = 0; v < visitedCount; ++v) {
                            if (visitedClones[v] == activeClone) { alreadyVisited = true; break; }
                        }
                        if (alreadyVisited) continue;
                        visitedClones[visitedCount++] = activeClone;
                        const bool ancestorScale = NPCFix::ActorAccess::RepairCollapsedAncestorBones(activeClone, root, kMinValidNodeScale);
                        touched |= ancestorScale;
                        scaleTouched |= ancestorScale;
                        touched |= NPCFix::ActorAccess::UncullAncestorNodes(activeClone, root);
                        const auto vis = NPCFix::ActorAccess::InspectSubtreeVisibility(activeClone, kMinValidNodeScale);
                        const bool fixPartScale = IsZeroScale(activeClone) || vis.AllGeometriesZeroScale();
                        if (NPCFix::ActorAccess::IsNodeCulled(activeClone) || vis.AllGeometriesCulled() || fixPartScale) {
                            const bool changed = NPCFix::ActorAccess::RepairSubtreeVisibility(activeClone, kMinValidNodeScale, fixPartScale);
                            touched |= changed;
                            if (changed && fixPartScale) scaleTouched = true;
                        }
                    }
                }
            }
            if (scaleTouched && root) {
                // Immediately refresh world transforms so corpses & static nodes become visible on the same frame.
                NPCFix::ActorAccess::UpdateNodeTransform<RE::NiAVObject, RE::NiUpdateData>(root);
            }
            return touched;
        }

        struct RepairOutcome
        {
            bool acted{};
            bool didDeepReset{};
        };

        RepairOutcome Repair(RE::Actor* actor, const RE::ActorHandle& handle, double now, bool forced)
        {
            if (!Eligible(actor, now)) {
                if (actor && config.verboseLogging) logger::info("NPC {:08X}: pending repair cancelled after safety recheck", actor->GetFormID());
                return {};
            }
            const auto key = handle.native_handle();
            const auto previousFailures = repairs.GetFailureCount(key);
            const bool allowClearLocked = forced || previousFailures == 0;
            const auto start = Now();
            const auto state = Inspect(actor, false, forced, false, allowClearLocked);
            const auto inspected = Now();
            if (!state.needsAction()) return {};

            const bool dead = actor->IsDead();
            const bool mounted = !dead && NPCFix::ActorAccess::IsOnMount(actor);
            const bool restrained = !dead && NPCFix::ActorAccess::IsLifeState(actor, RE::ACTOR_LIFE_STATE::kRestrained);
            const bool usingFurniture = !dead && NPCFix::ActorAccess::IsUsingFurniture(actor, RE::SIT_SLEEP_STATE::kNormal);

            constexpr std::uint32_t kDeepResetMask =
                FixPolicy::RefreshReason::Missing3D |
                FixPolicy::RefreshReason::MissingBiped |
                FixPolicy::RefreshReason::MissingFace |
                FixPolicy::RefreshReason::DetachedOrZeroScale;
            const std::uint32_t preStructuralMask = state.refreshMask
                & ~(FixPolicy::RefreshReason::BipedDesync
                    | FixPolicy::RefreshReason::CulledNode
                    | FixPolicy::RefreshReason::ZeroAlpha
                    | (!state.hasDetachedNode ? FixPolicy::RefreshReason::DetachedOrZeroScale : 0u));
            const bool ghostCorpseNeedsReload = dead
                && (state.refreshMask & (FixPolicy::RefreshReason::Missing3D | FixPolicy::RefreshReason::MissingBiped)) != 0;
            const bool deepResetSafe = ghostCorpseNeedsReload || (!dead && !mounted && !restrained && !usingFurniture);
            const bool preNeedsDeep = deepResetSafe && config.useDeep3DReset
                && (((preStructuralMask & kDeepResetMask) != 0)
                    || (previousFailures > 0 && (state.hasEquipTask() || state.refresh())));
            if (preNeedsDeep && now < nextDeepResetAllowed && !forced) {
                // Defer before modifying equipment so a required DoReset3D is never split from its equip pass.
                queue.ClearCooldown(key);
                queue.Add(key, handle, now, forced, config.cooldown, std::max(0.05, nextDeepResetAllowed - now));
                return {false, false};
            }

            cleanInventoryCache.erase(key);
            const bool applyEquipImmediately = previousFailures > 0 || preStructuralMask != FixPolicy::RefreshReason::None;

            double addSeconds = 0;
            double equipSeconds = 0;
            bool equippedAny = false;
            bool hadDesyncReEquip = false;
            bool desyncUnequipBlocked = false;
            std::uint8_t targetClothingMask = FixPolicy::ClothingMask::None;

            if (state.hasEquipTask()) {
                if (const auto manager = RE::ActorEquipManager::GetSingleton()) {
                    auto applyTask = [&](const EquipTask& task, std::uint8_t clothingBit) {
                        if (!task.Any()) return;
                        if (task.unequipOnly) {
                            const auto equipStart = Now();
                            auto* wornExtra = ResolveLiveEquipExtraData(actor, task.armor, true);
                            const bool unequipped = NPCFix::ActorAccess::UnequipObjectSafe(manager, actor, task.armor, wornExtra, false, false, false, true);
                            equipSeconds += Now() - equipStart;
                            if (unequipped) {
                                equippedAny = true;
                            } else {
                                desyncUnequipBlocked = true;
                            }
                            return;
                        }
                        if (task.addItem) {
                            const auto addStart = Now();
                            actor->AddObjectToContainer(task.armor, nullptr, 1, nullptr);
                            addSeconds += Now() - addStart;
                        }
                        if (task.clearCannotWear) {
                            ClearCannotWearOnUnwornItem(actor, task.armor);
                        }
                        const auto equipStart = Now();
                        if (task.reEquipDesync) {
                            auto* wornExtra = ResolveLiveEquipExtraData(actor, task.armor, true);
                            const bool unequipped = NPCFix::ActorAccess::UnequipObjectSafe(
                                manager, actor, task.armor, wornExtra, false, false, false, true);
                            hadDesyncReEquip = true;
                            if (!unequipped) {
                                desyncUnequipBlocked = true;
                                equipSeconds += Now() - equipStart;
                                return;
                            }
                        }
                        auto* equipExtra = ResolveLiveEquipExtraData(actor, task.armor, false);
                        // First attempt uses normal queued equip; retry uses immediate synchronous equip.
                        // Never pass forceEquip=true (sets ExtraCannotWear and breaks OStim/SexLab/BiS/follower mods).
                        manager->EquipObject(
                            actor, task.armor, equipExtra, 1, nullptr,
                            !applyEquipImmediately, false, false, applyEquipImmediately);
                        equipSeconds += Now() - equipStart;
                        equippedAny = true;
                        targetClothingMask |= clothingBit;
                    };
                    applyTask(state.unequipBrokenBodyTask, FixPolicy::ClothingMask::None);
                    applyTask(state.unequipBrokenHandsTask, FixPolicy::ClothingMask::None);
                    applyTask(state.unequipBrokenFeetTask, FixPolicy::ClothingMask::None);
                    applyTask(state.bodyTask, FixPolicy::ClothingMask::Body);
                    applyTask(state.modularChestTask, FixPolicy::ClothingMask::Body);
                    applyTask(state.modularPelvisTask, FixPolicy::ClothingMask::Body);
                    applyTask(state.handsTask, FixPolicy::ClothingMask::Hands);
                    applyTask(state.feetTask, FixPolicy::ClothingMask::Feet);
                }
            }

            bool directNodeFix = false;
            constexpr std::uint32_t kDirectFixMask =
                FixPolicy::RefreshReason::CulledNode |
                FixPolicy::RefreshReason::DetachedOrZeroScale |
                FixPolicy::RefreshReason::ZeroAlpha;
            if ((state.refreshMask & kDirectFixMask) != 0) {
                directNodeFix = ApplyDirectNodeFixes(actor, state.refreshMask, state.headCovered);
            }

            bool refreshed = false;
            bool usedDeepReset = false;
            double refreshDurationMs = 0.0;

            const std::uint32_t directOnlyMask =
                FixPolicy::RefreshReason::CulledNode
                | FixPolicy::RefreshReason::ZeroAlpha
                | (!state.hasDetachedNode ? FixPolicy::RefreshReason::DetachedOrZeroScale : 0u);
            const std::uint32_t structuralMask = state.refreshMask
                & ~(FixPolicy::RefreshReason::BipedDesync | (directNodeFix ? directOnlyMask : 0u));

            const bool needModelRebuild = (structuralMask != FixPolicy::RefreshReason::None)
                || desyncUnequipBlocked
                || (hadDesyncReEquip && (previousFailures > 0 || forced))
                || ((equippedAny || directNodeFix) && previousFailures > 0);

            if (needModelRebuild || equippedAny || directNodeFix) {
                if (repairs.CoalesceInFlight(key, handle, forced)) {
                    if (config.verboseLogging) {
                        logger::info("NPC {:08X}: duplicate repair verification suppressed; already in-flight", actor->GetFormID());
                    }
                } else {
                    if (needModelRebuild) {
                        // Corpses with Missing3D / MissingBiped have no loaded ragdoll to disrupt,
                        // and Update3DModel() is a no-op when Get3D()==nullptr; allow DoReset3D(false) to reload them.
                        const bool wantsDeep = deepResetSafe && config.useDeep3DReset
                            && ((state.refreshMask & kDeepResetMask) != 0 || desyncUnequipBlocked || previousFailures > 0 || forced);
                        const bool deepResetThrottled = wantsDeep && now < nextDeepResetAllowed && !forced;

                        if (deepResetThrottled && !equippedAny && !directNodeFix) {
                            // Defer cleanly until the 0.25s deep-reset spacing window expires instead of
                            // falling back to a previously-failed Update3DModel() and inflating backoff failures.
                            queue.ClearCooldown(key);
                            queue.Add(key, handle, now, forced, config.cooldown, std::max(0.05, nextDeepResetAllowed - now));
                            return {false, false};
                        }

                        bool failedDeadDeepReset = false;
                        const auto refreshStart = Now();
                        if (wantsDeep && !deepResetThrottled) {
                            usedDeepReset = NPCFix::ActorAccess::DeepReset3D(actor);
                            if (usedDeepReset) {
                                nextDeepResetAllowed = Now() + kDeepResetMinSpacingSeconds;
                                refreshed = true;
                            } else if (!dead) {
                                actor->Update3DModel();
                                refreshed = true;
                            } else {
                                failedDeadDeepReset = true;
                            }
                        } else if (!dead && (!wantsDeep || previousFailures == 0)) {
                            actor->Update3DModel();
                            refreshed = true;
                        }
                        const auto refreshFinished = Now();
                        if (refreshed) {
                            refreshDurationMs = std::max(0.0, (refreshFinished - refreshStart) * 1000.0);
                        }
                        if (failedDeadDeepReset) {
                            if (config.logFixes) {
                                logger::info("NPC {:08X}: corpse deep 3D reset unavailable (reason={}); backing off",
                                    actor->GetFormID(), FixPolicy::RefreshReason::Describe(state.refreshMask));
                            }
                            repairs.BeginRefresh(
                                key,
                                handle,
                                state.refreshMask,
                                state.snapshot,
                                Now(),
                                FixPolicy::kDefaultVerifyDelay,
                                0.0,
                                targetClothingMask);
                            return {true, false};
                        }
                    }

                    if (refreshed || equippedAny || directNodeFix) {
                        repairs.BeginRefresh(
                            key,
                            handle,
                            state.refreshMask,
                            state.snapshot,
                            Now(),
                            FixPolicy::kDefaultVerifyDelay,
                            refreshDurationMs,
                            targetClothingMask);
                    } else if (dead && needModelRebuild) {
                        // Dead actor with loaded 3D whose direct node fix had no effect (e.g. gore/FEC shader):
                        // register verification so exponential backoff prevents 5-second rescan loops.
                        repairs.BeginRefresh(
                            key,
                            handle,
                            state.refreshMask,
                            state.snapshot,
                            Now(),
                            FixPolicy::kDefaultVerifyDelay,
                            0.0,
                            targetClothingMask);
                        return {true, false};
                    }
                }
            }

            const auto finished = Now();
            if (finished - start >= kSlowWorkSeconds) {
                logger::info("NPC {:08X}: slow repair {:.1f} ms (inspect {:.1f}, add {:.1f}, equip {:.1f}, refresh {:.3f})",
                    actor->GetFormID(), (finished - start) * 1000, (inspected - start) * 1000,
                    addSeconds * 1000, equipSeconds * 1000, refreshDurationMs);
            }
            if (config.logFixes && (equippedAny || refreshed || directNodeFix)) {
                const char* method = refreshed
                    ? (usedDeepReset ? "DoReset3D" : "Update3DModel")
                    : (directNodeFix && !equippedAny ? "direct-node" : (applyEquipImmediately ? "equip-sync" : "equip-only"));
                logger::info(
                    "NPC {:08X}: repair applied (reason={}, slots={}, method={}, duration={:.3f} ms, directNodeFix={}, broken={}/{}/{}, body={}, mod={}/{}, hands={}, feet={}, state={}, inspect={:.3f} ms)",
                    actor->GetFormID(),
                    FixPolicy::RefreshReason::Describe(state.refreshMask),
                    DescribeBrokenPartMask(state.snapshot.brokenPartMask),
                    method,
                    refreshDurationMs,
                    directNodeFix,
                    state.unequipBrokenBodyTask.Any(),
                    state.unequipBrokenHandsTask.Any(),
                    state.unequipBrokenFeetTask.Any(),
                    state.bodyTask.Any(),
                    state.modularChestTask.Any(),
                    state.modularPelvisTask.Any(),
                    state.handsTask.Any(),
                    state.feetTask.Any(),
                    state.snapshot.Describe(),
                    (inspected - start) * 1000.0);
            }
            return {equippedAny || refreshed || directNodeFix, usedDeepReset};
        }

        void VerifyPendingRepairs(double now, double deadline, std::uint64_t epoch)
        {
            const std::size_t verifyBudget = std::max<unsigned>(config.maxScansPerFrame, 4u);
            std::size_t verified = 0;
            while (verified < verifyBudget && Now() < deadline) {
                if (!session.Current(epoch)) return;
                const auto due = repairs.TakeNextDue(now);
                if (!due) break;
                ++verified;
                const auto& [key, entry] = *due;
                const auto actor = entry.handle.get();
                if (!actor) continue;
                if (actor->IsDeleted() || actor->IsDisabled()) continue;
                const auto checkNow = Now();
                if (const auto reason = ProtectionReason(actor.get(), checkNow)) {
                    const auto cell = actor->GetParentCell();
                    const std::uint16_t limit = (!cell || !cell->IsAttached()) ? 3u : FixPolicy::kMaxVerifyDeferrals;
                    const bool deferred = repairs.DeferVerification(key, entry, checkNow, FixPolicy::kUnsafeVerifyDeferral, limit);
                    if (config.verboseLogging) {
                        logger::info("NPC {:08X}: post-repair check {} ({})",
                            actor->GetFormID(), deferred ? "deferred" : "abandoned after timeout", reason);
                    }
                    continue;
                }
                const auto inspectStart = Now();
                const auto current = Inspect(actor.get(), false, false, false);
                const auto checkElapsedMs = std::max(0.0, (Now() - inspectStart) * 1000.0);
                const auto result = repairs.CompleteVerification(key, entry, current.snapshot, Now(), config.cooldown);
                using Outcome = FixPolicy::RepairTracker<RE::ActorHandle>::VerificationOutcome;
                if (result.outcome == Outcome::Unresolved) {
                    queue.ClearCooldown(key);
                }
                if (config.logFixes || config.verboseLogging) {
                    if (result.outcome == Outcome::Resolved) {
                        logger::info(
                            "NPC {:08X}: repair resolved (reason={}, refreshDuration={:.3f} ms, elapsed={:.1f} ms, nextState={}, check={:.3f} ms, coalesced={})",
                            actor->GetFormID(),
                            FixPolicy::RefreshReason::Describe(result.targetMask),
                            result.repairDurationMs,
                            result.elapsedMs,
                            result.observedState.Describe(),
                            checkElapsedMs,
                            entry.coalescedCount);
                    } else {
                        logger::info(
                            "NPC {:08X}: repair unresolved (reason={}, slots={}, refreshDuration={:.3f} ms, elapsed={:.1f} ms, nextState={}, failures={}, nextRetryIn={:.1f}s, check={:.3f} ms, coalesced={})",
                            actor->GetFormID(),
                            FixPolicy::RefreshReason::Describe(result.targetMask),
                            DescribeBrokenPartMask(result.observedState.brokenPartMask),
                            result.repairDurationMs,
                            result.elapsedMs,
                            result.observedState.Describe(),
                            result.failures,
                            result.retryDelay,
                            checkElapsedMs,
                            entry.coalescedCount);
                    }
                }
                if (result.followUpRequested && current.needsAction()) {
                    if (result.outcome == Outcome::Resolved || entry.forceFollowUp) {
                        queue.ClearCooldown(key);
                        if (entry.forceFollowUp) repairs.ClearRetryTimer(key);
                        QueueActorFromInspection(actor.get(), entry.handle, Now(), entry.forceFollowUp, current);
                    }
                }
            }
        }
        void Update()
        {
            if (const auto cfgRev = Settings::GetSingleton().Revision(); cfgRev != appliedConfigRevision) {
                const auto nextConfig = Settings::GetSingleton().Capture();
                if (nextConfig.scanInterval != config.scanInterval) nextScan = Now() + nextConfig.scanInterval;
                if (nextConfig.startupDelay != config.startupDelay) readyAt = startedAt + nextConfig.startupDelay;
                if (nextConfig.bathingGrace != config.bathingGrace) bathingGuards.AdjustGrace(config.bathingGrace, nextConfig.bathingGrace);
                if (nextConfig.fixNakedness != config.fixNakedness || nextConfig.fixHandsAndFeet != config.fixHandsAndFeet
                    || nextConfig.respectModularOutfits != config.respectModularOutfits
                    || nextConfig.protectDeviousDevices != config.protectDeviousDevices
                    || nextConfig.protectBathingActors != config.protectBathingActors
                    || nextConfig.useDeep3DReset != config.useDeep3DReset
                    || nextConfig.ignoreFollowers != config.ignoreFollowers
                    || nextConfig.dressCorpses != config.dressCorpses || nextConfig.fixCorpseModels != config.fixCorpseModels) {
                    cleanInventoryCache.clear();
                }
                config = nextConfig;
                appliedConfigRevision = cfgRev;
            }
            const auto epoch = session.Capture();
            if (!epoch) return;
            Synchronize(*epoch);
            if (!session.Current(*epoch)) return;

            const auto now = Now();
            DrainSceneEvents(*epoch, now);

            const auto ui = RE::UI::GetSingleton();
            if (!ui || ui->IsMenuOpen(RE::MainMenu::MENU_NAME)) return;
            if (ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
                if (acceptLoadEvents.load(std::memory_order_relaxed)) {
                    acceptLoadEvents.store(false, std::memory_order_relaxed);
                }
                inbox.ClearLoaded();
                pendingLoadedRaw.clear();
                pendingLoadedActors.clear();
                wasInLoadingMenu = true;
                return;
            }
            if (ui->GameIsPaused()) return;
            if (wasInLoadingMenu) {
                wasInLoadingMenu = false;
                // Let newly transitioned cells settle briefly, then run a clean HighProcess scan instead of parsing clutter events.
                if (now >= readyAt && !discovery.IsActive()) {
                    nextScan = std::min(nextScan, now + 2.0);
                }
            }
            if (now < readyAt) return;

            if (!acceptLoadEvents.load(std::memory_order_relaxed)) {
                acceptLoadEvents.store(true, std::memory_order_relaxed);
            }

            const auto deadline = now + kFrameBudgetSeconds;
            DrainActorEvents(*epoch, now, deadline);
            if (Now() >= deadline || !session.Current(*epoch)) return;

            VerifyPendingRepairs(now, deadline, *epoch);
            if (Now() >= deadline || !session.Current(*epoch)) return;
            bool repaired = false;
            for (unsigned count = 0; count < config.maxFixesPerFrame && Now() < deadline; ++count) {
                if (!session.Current(*epoch)) return;
                const auto entry = queue.TakeNext(now);
                if (!entry) break;
                if (const auto actor = entry->handle.get()) {
                    const auto outcome = Repair(actor.get(), entry->handle, now, entry->forced);
                    if (outcome.acted && session.Current(*epoch)) {
                        queue.RecordAttempt(entry->handle.native_handle(), Now());
                        repaired = true;
                        if (outcome.didDeepReset) break;
                    }
                }
            }
            if (repaired || Now() >= deadline || !session.Current(*epoch)) return;
            const bool manualScan = session.ConsumeScan(*epoch);
            if (manualScan) {
                logger::info("Manual scan started");
                cleanInventoryCache.clear();
                outfitSlotMaskCache.clear();
                discovery.Start(true);
            } else if (!discovery.IsActive() && now >= nextScan) {
                discovery.Start(false);
            }
            if (discovery.IsActive() && Now() < deadline && checks.Size() <= static_cast<std::size_t>(config.maxScansPerFrame)) {
                StepDiscoveryPacket();
            }
            for (unsigned count = 0; count < config.maxScansPerFrame && Now() < deadline; ++count) {
                if (!session.Current(*epoch)) return;
                const auto entry = checks.TakeNext();
                if (!entry) break;
                if (const auto actor = entry->handle.get()) {
                    QueueActor(actor.get(), entry->handle, now, entry->forced, entry->containerEvent);
                }
            }
            if (now >= nextPrune && Now() < deadline) {
                const double retention = std::max(600.0, config.cooldown);
                queue.Prune(now, retention);
                repairs.Prune(now, retention);
                actorGuards.Prune(now);
                bathingGuards.Prune(now);
                std::erase_if(cleanInventoryCache, [&](const auto& row) { return now - row.second.verifiedAt > retention; });
                nextPrune = now + 60;
            }
        }
        class Events final : public RE::BSTEventSink<RE::TESObjectLoadedEvent>,
                             public RE::BSTEventSink<RE::TESContainerChangedEvent>,
                             public RE::BSTEventSink<RE::TESEquipEvent>,
                             public RE::BSTEventSink<SKSE::ModCallbackEvent>
        {
        public:
            RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
            {
                if (!acceptLoadEvents.load(std::memory_order_relaxed)) {
                    return RE::BSEventNotifyControl::kContinue;
                }
                const auto epoch = session.Capture();
                if (epoch && event && event->loaded && event->formID && event->formID != kPlayerRefFormID) {
                    inbox.PushLoaded(*epoch, event->formID);
                }
                return RE::BSEventNotifyControl::kContinue;
            }
            RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
            {
                const auto epoch = session.Capture();
                if (epoch && event) {
                    const auto oldID = event->oldContainer == kPlayerRefFormID ? 0u : event->oldContainer;
                    const auto newID = event->newContainer == kPlayerRefFormID ? 0u : event->newContainer;
                    if (oldID || newID) {
                        inbox.PushContainer(*epoch, oldID, newID, event->baseObj);
                    }
                }
                return RE::BSEventNotifyControl::kContinue;
            }
            RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* event, RE::BSTEventSource<RE::TESEquipEvent>*) override
            {
                const auto epoch = session.Capture();
                if (epoch && event && event->actor) {
                    const auto actorID = event->actor->GetFormID();
                    if (actorID && actorID != kPlayerRefFormID) {
                        inbox.PushEquip(*epoch, actorID, event->baseObject, event->equipped);
                    }
                }
                return RE::BSEventNotifyControl::kContinue;
            }
            RE::BSEventNotifyControl ProcessEvent(const SKSE::ModCallbackEvent* event, RE::BSTEventSource<SKSE::ModCallbackEvent>*) override
            {
                const auto epoch = session.Capture();
                if (!epoch || !event) return RE::BSEventNotifyControl::kContinue;
                const char* rawName = event->eventName.c_str();
                if (!rawName || !*rawName) return RE::BSEventNotifyControl::kContinue;
                const std::string_view name(rawName);
                if (name.size() > 96) return RE::BSEventNotifyControl::kContinue;
                std::array<char, 96> lowerBuf{};
                for (std::size_t i = 0; i < name.size(); ++i) {
                    lowerBuf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(name[i])));
                }
                const std::string_view lowerView(lowerBuf.data(), name.size());
                if (FixPolicy::Scenes::Recognized(lowerView)) {
                    const auto number = event->numArg;
                    const char* rawArg = event->strArg.c_str();
                    const std::string_view argument = rawArg ? std::string_view(rawArg) : std::string_view{};
                    std::string id = argument.size() <= 24 ? std::string(argument) : std::string{};
                    inbox.PushScene(*epoch, std::string(lowerView), std::move(id), number);
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };
        bool ReadHookMemory(std::uintptr_t address, std::span<std::uint8_t> bytes, bool executable)
        {
            MEMORY_BASIC_INFORMATION region{};
            const auto source = reinterpret_cast<const void*>(address);
            if (!address || !VirtualQuery(source, &region, sizeof(region)) || region.State != MEM_COMMIT ||
                (region.Protect & PAGE_GUARD)) return false;
            const auto protection = region.Protect & 0xFFu;
            const bool code = protection == PAGE_EXECUTE_READ || protection == PAGE_EXECUTE_READWRITE ||
                              protection == PAGE_EXECUTE_WRITECOPY;
            const bool readableData = protection == PAGE_READONLY || protection == PAGE_READWRITE ||
                                      protection == PAGE_WRITECOPY;
            if (!code && (executable || !readableData)) return false;
            const auto base = reinterpret_cast<std::uintptr_t>(region.BaseAddress);
            if (address < base || address - base >= region.RegionSize || bytes.size() > region.RegionSize - (address - base)) return false;
            std::memcpy(bytes.data(), source, bytes.size());
            return true;
        }
        struct MainUpdateHook
        {
            static void thunk(RE::Main* main) { original(main); Update(); }
            static inline REL::Relocation<decltype(thunk)> original;

            static bool Install(std::uintptr_t site)
            {
                const auto ownHook = reinterpret_cast<std::uintptr_t>(&thunk);
                const auto plan = NPCFix::MainUpdateChain::Inspect(site, ownHook, ReadHookMemory);
                if (!plan) return false;

                SKSE::AllocTrampoline(14);
                std::array<std::uint8_t, 6> current{};
                if (!ReadHookMemory(site, std::span(current).first(plan->width), true) || current != plan->bytes) return false;

                original = plan->previous;
                auto& trampoline = SKSE::GetTrampoline();
                if (plan->width == 5) {
                    (void)trampoline.write_call<5>(site, thunk);
                } else {
                    (void)trampoline.write_call<6>(site, thunk);
                }
                logger::info("Main update hook installed: {}-byte call, {} prior jump relay(s)", plan->width, plan->relays);
                return true;
            }
        };
    }
    bool ProcessFixes(bool force)
    {
        const auto epoch = session.Capture();
        if (!force || !epoch) return false;
        if (!session.RequestScan(*epoch)) return false;
        const auto selected = RE::Console::GetSelectedRef();
        const auto actor = selected ? selected->As<RE::Actor>() : nullptr;
        const auto handle = (actor && !actor->IsPlayerRef()) ? actor->GetHandle() : RE::ActorHandle{};
        if (handle) Submit(*epoch, [handle] {
            if (const auto target = handle.get()) {
                logger::info("Manual target {:08X} requested", target->GetFormID());
                ScheduleActor(target.get(), true);
            }
        });
        return true;
    }
    bool RequestScanFromMenu()
    {
        const auto epoch = session.Capture();
        return epoch && session.RequestScan(*epoch);
    }
    IntegrationStatus GetIntegrationStatus()
    {
        const auto flags = integrationFlags.load();
        return {bool(flags & 1), bool(flags & 2), bool(flags & 4), bool(flags & 8),
                bool(flags & 16), bool(flags & 32), bool(flags & 64)};
    }
    void ClearFixedActors()
    {
        acceptLoadEvents.store(false, std::memory_order_relaxed);
        inbox.Clear();
        session.Renew();
    }
    void SetGameActive(bool value)
    {
        if (!value) {
            acceptLoadEvents.store(false, std::memory_order_relaxed);
            inbox.Clear();
        }
        session.SetActive(value);
    }
    bool Install()
    {
        static bool installed{};
        if (installed) return true;
        appliedConfigRevision = Settings::GetSingleton().Revision();
        config = Settings::GetSingleton().Capture();
        const REL::Relocation<std::uintptr_t> site{RELOCATION_ID(35551, 36544), REL::VariantOffset(0x11F, 0x160, 0x11F)};
        if (!MainUpdateHook::Install(site.address())) {
            logger::error("NPC Fixer is inactive: the existing main-update call chain could not be validated.");
            return false;
        }
        static Events events;
        if (const auto source = SKSE::GetModCallbackEventSource()) source->AddEventSink(&events);
        if (const auto source = RE::ScriptEventSourceHolder::GetSingleton()) {
            source->AddEventSink<RE::TESObjectLoadedEvent>(&events);
            source->AddEventSink<RE::TESContainerChangedEvent>(&events);
            source->AddEventSink<RE::TESEquipEvent>(&events);
        }
        if (const auto data = RE::TESDataHandler::GetSingleton()) {
            followerFactions = {data->LookupForm<RE::TESFaction>(0x5C84E, "Skyrim.esm"), data->LookupForm<RE::TESFaction>(0xBDED9, "Skyrim.esm")};
            excludedSpecialRaces = {
                data->LookupForm<RE::TESRace>(0xCDD84, "Skyrim.esm"),    // WerewolfBeastRace
                data->LookupForm<RE::TESRace>(0x10760A, "Skyrim.esm"),   // MannequinRace
                data->LookupForm<RE::TESRace>(0x283A, "Dawnguard.esm")   // DLC1VampireBeastRace
            };
            ostimFaction = FindFactionRobust(
                data, 0xD93, "OStim.esp",
                {"OStimExcitementFaction", "OStimActorCountFaction", "OStimSceneFaction"},
                "OStim Excitement Faction", "Excitement", false);
            sexlabFaction = FindFactionRobust(
                data, 0xE50F, "SexLab.esm",
                {"SexLabAnimatingFaction", "sslAnimatingFaction", "SexLabAnimationFaction", "SexLabActiveFaction"},
                "SexLab Animating Faction", "Animating", true);
            bathingSpell = data->LookupForm<RE::SpellItem>(0x3D, "Bathing in Skyrim.esp");
            bathingEffects = {data->LookupForm<RE::EffectSetting>(0x2C, "Bathing in Skyrim.esp"),
                              data->LookupForm<RE::EffectSetting>(0x2F, "Bathing in Skyrim.esp")};

            // One-time pointer cache for race and Devious Devices keywords (eliminates runtime string scans).
            if constexpr (requires(RE::TESObjectARMO* a, RE::TESRace* r, RE::BGSKeyword* k) { a->HasKeyword(k); r->HasKeyword(k); }) {
                auto addUnique = [](auto& arr, std::size_t& count, RE::BGSKeyword* kw) {
                    if (!kw || count >= arr.size()) return;
                    for (std::size_t i = 0; i < count; ++i) {
                        if (arr[i] == kw) return;
                    }
                    arr[count++] = kw;
                };
                const auto& keywords = data->GetFormArray<RE::BGSKeyword>();
                for (auto* kw : keywords) {
                    if (!kw) continue;
                    const char* edid = kw->GetFormEditorID();
                    if (!edid || !*edid) continue;
                    const std::string_view sv(edid);
                    if (EqualCaseInsensitive(sv, "ActorTypeNPC")) cachedKeywords.actorTypeNPC = kw;
                    else if (EqualCaseInsensitive(sv, "ActorTypeHumanoid")) cachedKeywords.actorTypeHumanoid = kw;
                    else if (EqualCaseInsensitive(sv, "ActorTypeUndead")) cachedKeywords.actorTypeUndead = kw;
                    else if (EqualCaseInsensitive(sv, "ActorTypeDaedra")) cachedKeywords.actorTypeDaedra = kw;
                    else if (EqualCaseInsensitive(sv, "ActorTypeHorse") || EqualCaseInsensitive(sv, "ActorTypeAnimal")
                        || EqualCaseInsensitive(sv, "ActorTypeCreature") || EqualCaseInsensitive(sv, "ActorTypeDragon")
                        || EqualCaseInsensitive(sv, "ActorTypeDwarven") || EqualCaseInsensitive(sv, "ActorTypeTroll")
                        || EqualCaseInsensitive(sv, "ActorTypeGiant") || EqualCaseInsensitive(sv, "ActorTypeFamiliar")) {
                        addUnique(cachedKeywords.nonHumanoidRaces, cachedKeywords.nonHumanoidCount, kw);
                    } else if (sv.size() >= 4 && (sv[0] == 'z' || sv[0] == 'Z') && (sv[1] == 'a' || sv[1] == 'A')
                        && (sv[2] == 'd' || sv[2] == 'D') && sv[3] == '_') {
                        const bool heavy = EqualCaseInsensitive(sv, "zad_DeviousHeavyBondage")
                            || EqualCaseInsensitive(sv, "zad_DeviousArmbinder") || EqualCaseInsensitive(sv, "zad_DeviousArmbinderElbow")
                            || EqualCaseInsensitive(sv, "zad_DeviousYoke") || EqualCaseInsensitive(sv, "zad_DeviousYokeBB")
                            || EqualCaseInsensitive(sv, "zad_DeviousStraitJacket") || EqualCaseInsensitive(sv, "zad_DeviousPetsuit");
                        const bool pelvis = EqualCaseInsensitive(sv, "zad_DeviousBelt") || EqualCaseInsensitive(sv, "zad_DeviousChastityBelt")
                            || EqualCaseInsensitive(sv, "zad_DeviousHarness") || EqualCaseInsensitive(sv, "zad_DeviousSuit")
                            || EqualCaseInsensitive(sv, "zad_DeviousPlugVaginal") || EqualCaseInsensitive(sv, "zad_DeviousPlugAnal");
                        const bool chest = EqualCaseInsensitive(sv, "zad_DeviousBra") || EqualCaseInsensitive(sv, "zad_DeviousCorset")
                            || EqualCaseInsensitive(sv, "zad_DeviousHarness") || EqualCaseInsensitive(sv, "zad_DeviousSuit")
                            || EqualCaseInsensitive(sv, "zad_DeviousHeavyBondage") || EqualCaseInsensitive(sv, "zad_DeviousStraitJacket")
                            || EqualCaseInsensitive(sv, "zad_DeviousPetsuit");
                        const bool anyDD = heavy || pelvis || chest
                            || EqualCaseInsensitive(sv, "zad_Lockable") || EqualCaseInsensitive(sv, "zad_InventoryDevice")
                            || EqualCaseInsensitive(sv, "zad_DeviousBoots") || EqualCaseInsensitive(sv, "zad_DeviousGloves")
                            || EqualCaseInsensitive(sv, "zad_DeviousPiercingsVaginal");
                        if (anyDD) addUnique(cachedKeywords.ddAny, cachedKeywords.ddAnyCount, kw);
                        if (heavy) addUnique(cachedKeywords.ddHeavyBondage, cachedKeywords.ddHeavyBondageCount, kw);
                        if (pelvis) addUnique(cachedKeywords.ddPelvis, cachedKeywords.ddPelvisCount, kw);
                        if (chest) addUnique(cachedKeywords.ddChest, cachedKeywords.ddChestCount, kw);
                    }
                }
                cachedKeywords.resolved = (cachedKeywords.actorTypeNPC != nullptr);
            }
            const auto loaded = [data](const char* name) { const auto file = data->LookupModByName(name); return file && file->compileIndex != 0xFF; };
            integrationFlags = 1u | (loaded("OStim.esp") ? 2u : 0u) | (loaded("SexLab.esm") ? 4u : 0u) |
                (loaded("Bathing in Skyrim.esp") ? 8u : 0u) | (ostimFaction ? 16u : 0u) |
                (sexlabFaction ? 32u : 0u) | ((bathingSpell || bathingEffects[0] || bathingEffects[1]) ? 64u : 0u);
        }
        installed = true;
        logger::info("NPC Fixer v1.4.11 installed; optional OStim/SexLab faction guards: {}/{} (OStim={:08X}, SexLab={:08X})",
            ostimFaction != nullptr, sexlabFaction != nullptr,
            ostimFaction ? ostimFaction->GetFormID() : 0u,
            sexlabFaction ? sexlabFaction->GetFormID() : 0u);
        logger::info("Optional Bathing in Skyrim Renewed: {}; protection={}, post-bath grace={}s; modularOutfits={}, deviousDevices={} (cachedKW={}, ddKW={})",
            (bathingSpell || bathingEffects[0] || bathingEffects[1]) ? "detected" : "not detected",
            config.protectBathingActors, config.bathingGrace,
            config.respectModularOutfits, config.protectDeviousDevices,
            cachedKeywords.resolved, cachedKeywords.ddAnyCount);
        if (auto log = spdlog::default_logger()) log->flush();
        return true;
    }
}
