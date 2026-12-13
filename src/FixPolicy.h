// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace FixPolicy
{
    inline double Number(std::string_view text, double fallback, double minimum, double maximum)
    {
        const auto first = text.find_first_not_of(" \t\r\n");
        if (first == text.npos) return fallback;
        text = text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
        double value{};
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(value)) return fallback;
        return std::clamp(value, minimum, maximum);
    }
    inline bool Flag(std::string_view text, bool fallback)
    {
        constexpr auto bound = std::numeric_limits<double>::max();
        const auto value = Number(text, fallback ? 1.0 : 0.0, -bound, bound);
        return value == 0.0 ? false : value == 1.0 ? true : fallback;
    }
    inline std::optional<int> ThreadID(std::string_view text)
    {
        int result{};
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), result);
        if (error != std::errc{} || end != text.data() + text.size() || result < 0 || result > 16777215) return {};
        return result;
    }
    class Scenes
    {
    public:
        static bool Recognized(std::string_view name)
        {
            static constexpr std::array names{
                "ostim_thread_start", "ostim_thread_scenechanged", "ostim_thread_end", "ostim_start", "ostim_end", "ostim_totalend",
                "animationstart", "stagestart", "animationchange", "animationend", "sexlabsceneend", "sexlab_scene_end",
                "sexlabthreadend", "sexlab_thread_end", "sexlabend", "sexlab_end", "sl_animend", "hookanimationstart",
                "hookanimationstarting", "hookstageend", "hookstagestart", "hookorgasmstart", "hookanimationend"};
            return std::find(names.begin(), names.end(), name) != names.end();
        }
        bool Event(std::string_view name, std::string_view argument, float number, double now)
        {
            const auto id = std::isfinite(number) && number >= 0 && number <= 16777215 && std::floor(number) == number ?
                std::optional<int>(static_cast<int>(number)) : std::nullopt;
            if (name == "ostim_thread_start") {
                if (id) ostim.insert(*id);
            } else if (name == "ostim_thread_scenechanged") {
                if (id && !ostim.contains(*id)) grace = std::max(grace, now + 20.0);
            } else if (name == "ostim_thread_end") {
                if (id) ostim.erase(*id);
                grace = std::max(grace, now + 20.0);
            } else if (name == "ostim_start") {
                ostimMain = true;
            } else if (name == "ostim_end") {
                ostimMain = false;
                grace = std::max(grace, now + 20.0);
            } else if (name == "ostim_totalend") {
                ostim.clear(); ostimMain = false;
                grace = std::max(grace, now + 30.0);
            } else if (name == "animationstart") {
                if (const auto tid = ThreadID(argument)) sexlab.insert(*tid);
                else grace = std::max(grace, now + 60.0);
            } else if (name == "stagestart" || name == "animationchange") {
                const auto tid = ThreadID(argument);
                if (!tid || !sexlab.contains(*tid)) grace = std::max(grace, now + 60.0);
            } else if (name == "animationend") {
                if (const auto tid = ThreadID(argument)) sexlab.erase(*tid);
                grace = std::max(grace, now + 45.0);
            } else if (name == "sexlabsceneend" || name == "sexlab_scene_end" || name == "sexlabthreadend" ||
                       name == "sexlab_thread_end" || name == "sexlabend" || name == "sexlab_end" || name == "sl_animend") {
                grace = std::max(grace, now + 45.0);
            } else if (name == "hookanimationstart" || name == "hookanimationstarting" || name == "hookstageend" ||
                       name == "hookstagestart" || name == "hookorgasmstart") {
                grace = std::max(grace, now + 60.0);
            } else if (name == "hookanimationend") {
                grace = std::max(grace, now + 45.0);
            } else return false;
            return true;
        }
        bool OStimActive() const { return ostimMain || !ostim.empty(); }
        bool SexLabActive() const { return !sexlab.empty(); }
        bool Active() const { return OStimActive() || SexLabActive(); }
        bool Protected(double now) const { return Active() || now < grace; }
        void Reset() { ostim.clear(); sexlab.clear(); ostimMain = false; grace = 0; }
    private:
        std::unordered_set<int> ostim, sexlab;
        bool ostimMain{};
        double grace{};
    };
    class ActorGuards
    {
    public:
        bool Protected(std::uint32_t handle, double now, bool ostimMember, int sexlabRank,
            bool graphActive, bool globalActive, bool globalProtected, bool participantStatesAvailable = false)
        {
            const bool current = ostimMember || sexlabRank > 0 || graphActive || (globalActive && !participantStatesAvailable);
            if (current) {
                expires[handle] = now + 90.0;
                return true;
            }
            // During an active known-framework scene, unrelated NPCs stay repairable.
            // Keep the bounded post-scene redressing window (globalProtected && !globalActive)
            // so participants whose faction was removed before redressing finishes remain safe.
            if (globalProtected && (!globalActive || !participantStatesAvailable)) return true;
            const auto found = expires.find(handle);
            return found != expires.end() && now < found->second;
        }
        void Prune(double now) { std::erase_if(expires, [now](const auto& row) { return now >= row.second; }); }
        void Reset() { expires.clear(); }
    private:
        std::unordered_map<std::uint32_t, double> expires;
    };
    class BathingGuards
    {
    public:
        bool Protected(std::uint32_t handle, double now, bool bathing, double grace)
        {
            if (bathing) {
                expires[handle] = now + grace;
                return true;
            }
            const auto found = expires.find(handle);
            return found != expires.end() && now < found->second;
        }
        void AdjustGrace(double previous, double next)
        {
            for (auto& row : expires) row.second += next - previous;
        }
        void Prune(double now) { std::erase_if(expires, [now](const auto& row) { return now >= row.second; }); }
        void Reset() { expires.clear(); }
    private:
        std::unordered_map<std::uint32_t, double> expires;
    };
    class Session
    {
    public:
        using Token = std::uint64_t;
        std::optional<Token> Capture() const
        {
            const auto token = state.load() & ~scanFlag;
            return (token & activeFlag) ? std::optional<Token>(token) : std::nullopt;
        }
        bool Current(Token token) const { return (token & activeFlag) && (state.load() & ~scanFlag) == token; }
        bool RequestScan(Token token)
        {
            if (!(token & activeFlag) || (token & scanFlag)) return false;
            auto previous = state.load();
            while ((previous & ~scanFlag) == token) {
                if (previous & scanFlag) return true;
                if (state.compare_exchange_weak(previous, previous | scanFlag)) return true;
            }
            return false;
        }
        bool ConsumeScan(Token token)
        {
            if (!(token & activeFlag) || (token & scanFlag)) return false;
            auto expected = token | scanFlag;
            return state.compare_exchange_strong(expected, token);
        }
        void SetActive(bool active)
        {
            auto previous = state.load();
            while (!state.compare_exchange_weak(previous, ((previous & ~flags) + epochStep) | Token{active})) {}
        }
        void Renew()
        {
            auto previous = state.load();
            while (!state.compare_exchange_weak(previous, ((previous & ~flags) + epochStep) | (previous & activeFlag))) {}
        }
    private:
        static constexpr Token activeFlag = 1, scanFlag = 2, flags = 3, epochStep = 4;
        std::atomic<Token> state{};
    };
    template <class Handle>
    class Requests
    {
    public:
        struct Entry { Handle handle; bool forced; bool containerEvent{}; };
        bool Add(std::uint32_t id, Handle handle, bool forced, bool containerEvent = false)
        {
            const auto [found, inserted] = pending.try_emplace(id, Entry{handle, forced, containerEvent});
            if (!inserted) {
                found->second.handle = handle;
                found->second.forced |= forced;
                found->second.containerEvent |= containerEvent;
                return false;
            }
            order.push_back(id);
            return true;
        }
        std::optional<Entry> TakeNext()
        {
            if (order.empty()) return {};
            const auto found = pending.find(order.front());
            const auto entry = found->second;
            pending.erase(found);
            order.pop_front();
            return entry;
        }
        std::vector<Entry> Take(std::size_t budget)
        {
            std::vector<Entry> result;
            result.reserve(std::min(budget, pending.size()));
            while (result.size() < budget && !order.empty()) {
                result.push_back(*TakeNext());
            }
            return result;
        }
        void Reset() { pending.clear(); order.clear(); }
        std::size_t Size() const { return pending.size(); }
    private:
        std::unordered_map<std::uint32_t, Entry> pending;
        std::deque<std::uint32_t> order;
    };
    template <class Handle>
    class Queue
    {
    public:
        struct Entry { Handle handle; double due; bool forced; };
        bool Contains(std::uint32_t id) const { return pending.contains(id); }
        void ClearCooldown(std::uint32_t id) { attempts.erase(id); }
        bool CanAdd(std::uint32_t id, double now, bool forced, double cooldown) const
        {
            if (pending.contains(id)) return false;
            const auto recent = attempts.find(id);
            return forced || recent == attempts.end() || now - recent->second >= cooldown;
        }
        bool Add(std::uint32_t id, Handle handle, double now, bool forced, double cooldown, double delaySeconds = 0.5)
        {
            if (auto found = pending.find(id); found != pending.end()) {
                found->second.handle = handle;
                found->second.forced |= forced;
                return false;
            }
            const auto recent = attempts.find(id);
            if (!forced && recent != attempts.end() && now - recent->second < cooldown) return false;
            pending.emplace(id, Entry{handle, now + std::max(delaySeconds, 0.0), forced});
            order.push_back(id);
            return true;
        }
        void RecordAttempt(std::uint32_t id, double now) { attempts.insert_or_assign(id, now); }
        std::optional<Entry> TakeNext(double now)
        {
            std::size_t scanned = 0;
            const auto limit = order.size();
            while (scanned < limit && !order.empty()) {
                const auto id = order.front();
                order.pop_front();
                ++scanned;
                const auto found = pending.find(id);
                if (found == pending.end()) continue;
                if (found->second.due > now) {
                    order.push_back(id);
                    continue;
                }
                const auto entry = found->second;
                pending.erase(found);
                return entry;
            }
            return {};
        }
        std::vector<Entry> Take(double now, std::size_t budget)
        {
            std::vector<Entry> result;
            result.reserve(std::min(budget, pending.size()));
            while (result.size() < budget && !order.empty()) {
                const auto entry = TakeNext(now);
                if (!entry) break;
                result.push_back(*entry);
            }
            return result;
        }
        void Prune(double now, double retention)
        {
            std::erase_if(attempts, [&](const auto& row) { return now - row.second > retention && !pending.contains(row.first); });
        }
        void Reset() { pending.clear(); attempts.clear(); order.clear(); }
        std::size_t Size() const { return pending.size(); }
    private:
        std::unordered_map<std::uint32_t, Entry> pending;
        std::unordered_map<std::uint32_t, double> attempts;
        std::deque<std::uint32_t> order;
    };

    namespace ClothingMask
    {
        inline constexpr std::uint8_t None = 0;
        inline constexpr std::uint8_t Body = 1u << 0;
        inline constexpr std::uint8_t Hands = 1u << 1;
        inline constexpr std::uint8_t Feet = 1u << 2;
    }

    namespace RefreshReason
    {
        inline constexpr std::uint32_t None = 0;
        inline constexpr std::uint32_t Missing3D = 1u << 0;
        inline constexpr std::uint32_t MissingFace = 1u << 1;
        inline constexpr std::uint32_t MissingBodyClone = 1u << 2;
        inline constexpr std::uint32_t MissingPartClone = 1u << 3;
        inline constexpr std::uint32_t CulledNode = 1u << 4;
        inline constexpr std::uint32_t DetachedOrZeroScale = 1u << 5;
        inline constexpr std::uint32_t BipedDesync = 1u << 6;
        inline constexpr std::uint32_t ZeroAlpha = 1u << 7;
        inline constexpr std::uint32_t MissingBiped = 1u << 8;

        inline std::string Describe(std::uint32_t mask)
        {
            if (mask == None) return "none";
            std::string out;
            const auto append = [&](std::uint32_t bit, std::string_view label) {
                if ((mask & bit) == 0) return;
                if (!out.empty()) out += '+';
                out += label;
            };
            append(Missing3D, "missing-3d");
            append(MissingBiped, "missing-biped");
            append(MissingFace, "missing-face");
            append(MissingBodyClone, "missing-body-clone");
            append(MissingPartClone, "missing-part-clone");
            append(CulledNode, "culled-node");
            append(DetachedOrZeroScale, "detached-or-zero-scale");
            append(BipedDesync, "biped-desync");
            append(ZeroAlpha, "zero-alpha");
            return out.empty() ? "unknown" : out;
        }
    }

    struct ActorStateSnapshot
    {
        bool dead{};
        bool hasRoot{};
        bool missingFace{};
        bool hasBodyArmor{};
        bool hasBodyClone{};
        bool naked{};
        std::uint32_t bodyItemForm{};
        std::uint32_t refreshMask{RefreshReason::None};
        bool missingHands{};
        bool missingFeet{};
        std::uint32_t handsItemForm{};
        std::uint32_t feetItemForm{};
        std::uint8_t brokenPartMask{};

        bool operator==(const ActorStateSnapshot&) const = default;

        bool HasStateChangeFrom(const ActorStateSnapshot& previous) const
        {
            return dead != previous.dead
                || hasRoot != previous.hasRoot
                || missingFace != previous.missingFace
                || hasBodyArmor != previous.hasBodyArmor
                || hasBodyClone != previous.hasBodyClone
                || naked != previous.naked
                || missingHands != previous.missingHands
                || missingFeet != previous.missingFeet
                || bodyItemForm != previous.bodyItemForm
                || handsItemForm != previous.handsItemForm
                || feetItemForm != previous.feetItemForm
                || brokenPartMask != previous.brokenPartMask
                || refreshMask != previous.refreshMask;
        }

        std::string Describe() const
        {
            std::string text;
            const auto append = [&](std::string_view token) {
                if (!text.empty()) text += ',';
                text += token;
            };
            if (refreshMask != RefreshReason::None) append(RefreshReason::Describe(refreshMask));
            if (naked) append("naked-body");
            if (missingHands) append("missing-hands");
            if (missingFeet) append("missing-feet");
            if (!hasRoot && refreshMask == RefreshReason::None) append("no-3d-skipped");
            if (missingFace && (refreshMask & RefreshReason::MissingFace) == 0) append("missing-face-covered");
            if (text.empty()) append("ok");
            if (dead) append("dead");
            return text;
        }
    };

    struct InventoryDecisionInput
    {
        bool diagnostic{};
        bool hasBiped{};
        bool hasUsableBodyArmor{};
        bool hasBodyClone{};
        bool missingHead{};
        bool hasPartFault{};
        bool needsHandsOrFeetCheck{};
    };

    inline bool ShouldRunFullInventory(const InventoryDecisionInput& input)
    {
        return input.diagnostic
            || input.missingHead
            || !input.hasBiped
            || !input.hasUsableBodyArmor
            || !input.hasBodyClone
            || input.hasPartFault
            || input.needsHandsOrFeetCheck;
    }

    inline constexpr double kDefaultVerifyDelay = 1.5;
    inline constexpr double kUnsafeVerifyDeferral = 1.0;
    inline constexpr std::uint16_t kMaxVerifyDeferrals = 30;
    inline constexpr double kFastEscalationDelay = 8.0;
    inline constexpr double kMinRetryBaseDelay = 25.0;
    inline constexpr double kMaxRetryDelay = 600.0;

    inline double ComputeRetryDelay(std::uint32_t failures, double cooldown)
    {
        if (failures == 0) return std::max(cooldown, 0.0);
        // Fast first retry so an Update3DModel / equip failure escalates promptly to DoReset3D.
        if (failures == 1) return kFastEscalationDelay;
        const double base = std::max(kMinRetryBaseDelay, cooldown);
        const double cap = std::max(base, kMaxRetryDelay);
        const std::uint32_t shift = std::min<std::uint32_t>(failures - 2, 6u);
        const double scaled = base * static_cast<double>(1ull << shift);
        return std::min(scaled, cap);
    }

    template <class Handle>
    class RepairTracker
    {
    public:
        struct PendingVerification
        {
            Handle handle{};
            std::uint32_t targetMask{RefreshReason::None};
            double issuedAt{};
            double verifyAt{};
            double repairDurationMs{};
            std::uint32_t coalescedCount{};
            bool forceFollowUp{};
            ActorStateSnapshot baseline{};
            std::uint8_t targetClothingMask{ClothingMask::None};
            std::uint16_t deferCount{};
        };

        struct FailureState
        {
            std::uint32_t failures{};
            double nextRetryAt{};
            double lastFailureAt{};
            std::uint32_t lastMask{RefreshReason::None};
            ActorStateSnapshot lastSnapshot{};
        };

        enum class VerificationOutcome
        {
            None,
            Resolved,
            Unresolved
        };

        struct VerificationResult
        {
            VerificationOutcome outcome{VerificationOutcome::None};
            std::uint32_t targetMask{RefreshReason::None};
            std::uint32_t observedMask{RefreshReason::None};
            double repairDurationMs{};
            double elapsedMs{};
            std::uint32_t failures{};
            double retryDelay{};
            bool followUpRequested{};
            ActorStateSnapshot observedState{};
        };

        bool IsInFlight(std::uint32_t id) const { return pending.contains(id); }

        std::uint32_t GetFailureCount(std::uint32_t id) const
        {
            const auto found = failures.find(id);
            return found != failures.end() ? found->second.failures : 0u;
        }

        bool CoalesceInFlight(std::uint32_t id, Handle handle, bool force)
        {
            const auto found = pending.find(id);
            if (found == pending.end()) return false;
            found->second.handle = handle;
            found->second.forceFollowUp |= force;
            ++found->second.coalescedCount;
            return true;
        }

        void BeginRefresh(
            std::uint32_t id,
            Handle handle,
            std::uint32_t targetMask,
            const ActorStateSnapshot& baseline,
            double now,
            double verifyDelay,
            double repairDurationMs,
            std::uint8_t targetClothingMask = ClothingMask::None)
        {
            const PendingVerification entry{
                handle,
                targetMask,
                now,
                now + std::max(verifyDelay, 0.0),
                std::max(repairDurationMs, 0.0),
                0,
                false,
                baseline,
                targetClothingMask,
                0
            };
            const auto [it, inserted] = pending.insert_or_assign(id, entry);
            if (inserted) verifyOrder.push_back(id);
        }

        std::optional<std::pair<std::uint32_t, PendingVerification>> TakeNextDue(double now)
        {
            std::size_t scanned = 0;
            const auto limit = verifyOrder.size();
            while (scanned < limit && !verifyOrder.empty()) {
                const auto id = verifyOrder.front();
                verifyOrder.pop_front();
                ++scanned;
                const auto found = pending.find(id);
                if (found == pending.end()) continue;
                if (found->second.verifyAt > now) {
                    verifyOrder.push_back(id);
                    continue;
                }
                auto entry = found->second;
                pending.erase(found);
                return std::pair{id, entry};
            }
            return {};
        }

        bool DeferVerification(
            std::uint32_t id,
            PendingVerification entry,
            double now,
            double deferSeconds,
            std::uint16_t maxDeferrals = kMaxVerifyDeferrals)
        {
            if (entry.deferCount >= maxDeferrals) {
                return false;
            }
            ++entry.deferCount;
            entry.verifyAt = now + std::max(deferSeconds, 0.1);
            const auto [it, inserted] = pending.try_emplace(id, entry);
            if (!inserted) {
                it->second.handle = entry.handle;
                it->second.verifyAt = std::max(it->second.verifyAt, entry.verifyAt);
                it->second.forceFollowUp |= entry.forceFollowUp;
                it->second.deferCount = std::max(it->second.deferCount, entry.deferCount);
                return true;
            }
            verifyOrder.push_back(id);
            return true;
        }

        VerificationResult CompleteVerification(
            std::uint32_t id,
            const PendingVerification& entry,
            const ActorStateSnapshot& observed,
            double now,
            double cooldown)
        {
            const double elapsedMs = std::max(0.0, (now - entry.issuedAt) * 1000.0);

            const bool checkBody = (entry.targetClothingMask & ClothingMask::Body) != 0
                || (entry.targetMask == RefreshReason::None && entry.targetClothingMask == ClothingMask::None);
            const bool checkHands = (entry.targetClothingMask & ClothingMask::Hands) != 0
                || (entry.targetMask == RefreshReason::None && entry.targetClothingMask == ClothingMask::None);
            const bool checkFeet = (entry.targetClothingMask & ClothingMask::Feet) != 0
                || (entry.targetMask == RefreshReason::None && entry.targetClothingMask == ClothingMask::None);

            const bool bodyStillNaked = checkBody && entry.baseline.naked && observed.naked;
            const bool handsStillMissing = checkHands && entry.baseline.missingHands && observed.missingHands;
            const bool feetStillMissing = checkFeet && entry.baseline.missingFeet && observed.missingFeet;
            const bool clothingResolved = !bodyStillNaked && !handsStillMissing && !feetStillMissing;
            const bool clothingProgressed = (checkBody && entry.baseline.naked && !observed.naked)
                || (checkHands && entry.baseline.missingHands && !observed.missingHands)
                || (checkFeet && entry.baseline.missingFeet && !observed.missingFeet);

            bool modelResolved = true;
            const bool lost3DUnexpectedly = (observed.refreshMask & RefreshReason::Missing3D) != 0;
            if (entry.targetMask != RefreshReason::None) {
                const std::uint32_t directOverlap = observed.refreshMask & entry.targetMask;
                modelResolved = (directOverlap == 0) && !lost3DUnexpectedly;
            } else if (lost3DUnexpectedly) {
                modelResolved = false;
            } else if (observed.refreshMask != RefreshReason::None && !clothingProgressed) {
                modelResolved = false;
            }

            const bool resolved = modelResolved && clothingResolved;

            if (resolved) {
                failures.erase(id);
                const bool stillNeedsWork = observed.refreshMask != RefreshReason::None
                    || (checkBody && observed.naked)
                    || (checkHands && observed.missingHands)
                    || (checkFeet && observed.missingFeet);
                return VerificationResult{
                    VerificationOutcome::Resolved,
                    entry.targetMask,
                    observed.refreshMask,
                    entry.repairDurationMs,
                    elapsedMs,
                    0,
                    0.0,
                    entry.forceFollowUp || stillNeedsWork,
                    observed
                };
            }

            auto& state = failures[id];
            ++state.failures;
            const double retryDelay = ComputeRetryDelay(state.failures, cooldown);
            state.nextRetryAt = now + retryDelay;
            state.lastFailureAt = now;
            state.lastMask = observed.refreshMask;
            state.lastSnapshot = observed;

            return VerificationResult{
                VerificationOutcome::Unresolved,
                entry.targetMask,
                observed.refreshMask,
                entry.repairDurationMs,
                elapsedMs,
                state.failures,
                retryDelay,
                entry.forceFollowUp,
                observed
            };
        }

        bool IsInBackoff(std::uint32_t id, double now) const
        {
            const auto found = failures.find(id);
            return found != failures.end() && now < found->second.nextRetryAt;
        }

        std::optional<FailureState> GetFailureState(std::uint32_t id) const
        {
            const auto found = failures.find(id);
            if (found == failures.end()) return {};
            return found->second;
        }

        bool EvaluateStateChangeDuringBackoff(std::uint32_t id, const ActorStateSnapshot& observed)
        {
            const auto found = failures.find(id);
            if (found == failures.end()) return false;
            if (!observed.HasStateChangeFrom(found->second.lastSnapshot)) return false;
            if (observed.dead != found->second.lastSnapshot.dead
                || observed.bodyItemForm != found->second.lastSnapshot.bodyItemForm
                || observed.handsItemForm != found->second.lastSnapshot.handsItemForm
                || observed.feetItemForm != found->second.lastSnapshot.feetItemForm) {
                failures.erase(found);
            } else {
                found->second.nextRetryAt = 0.0;
            }
            return true;
        }

        void ClearRetryTimer(std::uint32_t id)
        {
            if (const auto found = failures.find(id); found != failures.end()) {
                found->second.nextRetryAt = 0.0;
            }
        }

        void RemovePending(std::uint32_t id) { pending.erase(id); }

        std::size_t PendingCount() const { return pending.size(); }
        std::size_t TrackedFailureCount() const { return failures.size(); }

        void Prune(double now, double retention)
        {
            std::erase_if(failures, [&](const auto& row) {
                return !pending.contains(row.first) && now >= row.second.nextRetryAt && now - row.second.lastFailureAt > retention;
            });
        }

        void Reset()
        {
            pending.clear();
            verifyOrder.clear();
            failures.clear();
        }

    private:
        std::unordered_map<std::uint32_t, PendingVerification> pending;
        std::deque<std::uint32_t> verifyOrder;
        std::unordered_map<std::uint32_t, FailureState> failures;
    };

    template <class Handle>
    class IncrementalDiscovery
    {
    public:
        enum class Stage
        {
            Idle,
            HighProcess,
            CollectCell,
            DrainCell
        };

        void Start(bool force)
        {
            if (stage == Stage::Idle) {
                stage = Stage::HighProcess;
                forceSweep = force;
                highCursor = 0;
                cellCursor = 0;
                cellActors.clear();
                seenInSweep.clear();
                return;
            }
            if (force && !forceSweep) {
                stage = Stage::HighProcess;
                forceSweep = true;
                highCursor = 0;
                cellCursor = 0;
                cellActors.clear();
                seenInSweep.clear();
            }
        }

        Stage CurrentStage() const { return stage; }
        bool IsActive() const { return stage != Stage::Idle; }
        bool IsForced() const { return forceSweep; }

        template <class Container, class Callback>
        std::size_t StepHighProcess(const Container& handles, std::size_t packetBudget, Callback&& onHandle)
        {
            if (stage != Stage::HighProcess) return 0;
            if (packetBudget == 0) packetBudget = 1;
            std::size_t steps = 0;
            const std::size_t total = handles.size();
            while (highCursor < total && steps < packetBudget) {
                const auto& handle = handles[highCursor++];
                ++steps;
                if (!handle) continue;
                const auto id = handle.native_handle();
                if (seenInSweep.insert(id).second) {
                    onHandle(id, handle, forceSweep);
                }
            }
            if (highCursor >= total) {
                stage = Stage::CollectCell;
            }
            return steps;
        }

        void BeginCellCollection()
        {
            if (stage == Stage::CollectCell) {
                cellCursor = 0;
                cellActors.clear();
            }
        }

        bool HasSeen(std::uint32_t id) const { return seenInSweep.contains(id); }

        void AcceptCellHandle(std::uint32_t id, Handle handle)
        {
            if (stage != Stage::CollectCell || !handle) return;
            if (seenInSweep.insert(id).second) {
                cellActors.emplace_back(id, handle);
            }
        }

        void FinishCellCollection(bool hasCell)
        {
            if (stage != Stage::CollectCell) return;
            if (!hasCell || cellActors.empty()) {
                Complete();
                return;
            }
            stage = Stage::DrainCell;
            cellCursor = 0;
        }

        template <class Callback>
        std::size_t StepCellActors(std::size_t packetBudget, Callback&& onHandle)
        {
            if (stage != Stage::DrainCell) return 0;
            if (packetBudget == 0) packetBudget = 1;
            std::size_t steps = 0;
            while (cellCursor < cellActors.size() && steps < packetBudget) {
                const auto& [id, handle] = cellActors[cellCursor++];
                ++steps;
                if (handle) onHandle(id, handle, forceSweep);
            }
            if (cellCursor >= cellActors.size()) {
                Complete();
            }
            return steps;
        }

        void Reset()
        {
            Complete();
        }

    private:
        void Complete()
        {
            stage = Stage::Idle;
            forceSweep = false;
            highCursor = 0;
            cellCursor = 0;
            cellActors.clear();
            seenInSweep.clear();
        }

        Stage stage{Stage::Idle};
        bool forceSweep{};
        std::size_t highCursor{};
        std::size_t cellCursor{};
        std::vector<std::pair<std::uint32_t, Handle>> cellActors;
        std::unordered_set<std::uint32_t> seenInSweep;
    };
}
