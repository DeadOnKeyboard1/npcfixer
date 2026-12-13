// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#pragma once
#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <type_traits>

namespace NPCFix::ActorAccess
{
    struct SubtreeVisibility
    {
        std::size_t totalGeometries{};
        std::size_t culledGeometries{};
        std::size_t zeroScaleGeometries{};

        bool AllGeometriesCulled() const { return totalGeometries > 0 && culledGeometries == totalGeometries; }
        bool AllGeometriesZeroScale() const { return totalGeometries > 0 && zeroScaleGeometries == totalGeometries; }
    };

    template<class Actor, class Topics>
    bool IsCurrentDialogueSpeaker(Actor* actor, Topics* topics)
    {
        // A remembered dialogue target is not an active conversation. The menu
        // manager checks both the open-dialogue state and the actual speaker.
        return actor && topics && topics->IsCurrentSpeaker(actor->GetHandle());
    }
    template<class Actor, class Effect>
    bool HasEffect(Actor* actor, Effect* effect)
    {
        if (!actor || !effect) return false;
        // Cross-runtime Actor's C++ secondary-base offsets are not the game's
        // object layout. Ask the engine for its actual MagicTarget subobject.
        const auto target = actor->GetMagicTarget();
        return target && target->HasMagicEffect(effect);
    }
    template<class Actor, class Archetype>
    bool HasEffectArchetype(Actor* actor, Archetype archetype)
    {
        if (!actor) return false;
        const auto target = actor->GetMagicTarget();
        return target && target->HasEffectWithArchetype(archetype);
    }
    template<class Actor, class ExtraType>
    bool HasExtraDataType(Actor* actor, ExtraType type)
    {
        if (!actor) return false;
        if constexpr (requires(Actor* a, ExtraType t) { { a->extraList.HasType(t) } -> std::convertible_to<bool>; }) {
            return static_cast<bool>(actor->extraList.HasType(type));
        }
        return false;
    }
    template<class ExtraList>
    std::int32_t GetExtraListCount(ExtraList* xList)
    {
        if (!xList) return 1;
        if constexpr (requires(ExtraList* x) { { x->GetCount() } -> std::convertible_to<std::int32_t>; }) {
            const auto c = static_cast<std::int32_t>(xList->GetCount());
            return c > 0 ? c : 1;
        }
        return 1;
    }
    template<class ExtraList, class ExtraType>
    bool RemoveExtraDataType(ExtraList* xList, ExtraType type)
    {
        if (!xList) return false;
        if constexpr (requires(ExtraList* x, ExtraType t) { x->RemoveByType(t); }) {
            if (xList->HasType(type)) {
                xList->RemoveByType(type);
                return true;
            }
        }
        return false;
    }
    template<class Actor, class Callback>
    bool ForEachBaseContainerObject(Actor* actor, Callback&& callback)
    {
        if (!actor) return false;
        if constexpr (requires(Actor* a) { a->GetContainer(); }) {
            const auto container = actor->GetContainer();
            if (!container) return true;
            if constexpr (requires(decltype(container) c) { c->containerObjects; c->numContainerObjects; }) {
                if (!container->containerObjects || container->numContainerObjects == 0) return true;
                for (std::uint32_t i = 0; i < container->numContainerObjects; ++i) {
                    if (const auto* entry = container->containerObjects[i]; entry && entry->obj && entry->count > 0) {
                        callback(entry->obj, static_cast<std::int32_t>(entry->count));
                    }
                }
                return true;
            }
        }
        return false;
    }
    template<class Actor, class State>
    bool HasSitSleepState(Actor* actor, State expected)
    {
        const auto state = actor ? actor->AsActorState() : nullptr;
        return state && state->GetSitSleepState() == expected;
    }
    template<class Actor, class State>
    bool IsUsingFurniture(Actor* actor, State normalState)
    {
        const auto state = actor ? actor->AsActorState() : nullptr;
        return state && state->GetSitSleepState() != normalState;
    }
    template<class Actor, class State>
    bool IsSleepingOrBedTransition(Actor* actor, State wantToSleep, State wantToWake)
    {
        const auto state = actor ? actor->AsActorState() : nullptr;
        if (!state) return false;
        const auto current = state->GetSitSleepState();
        // Covers kWantToSleep (5), kWaitingForSleepAnim (6), kIsSleeping (7), kWantToWake (8).
        return current >= wantToSleep && current <= wantToWake;
    }
    template<class Actor, class KnockState>
    bool IsInRagdollState(Actor* actor, KnockState normalKnockState)
    {
        if (!actor) return false;
        if (const auto state = actor->AsActorState()) {
            if constexpr (requires { state->GetKnockState(); }) {
                if (state->GetKnockState() != normalKnockState) return true;
            }
        }
        if constexpr (requires(Actor* a) { { a->IsInRagdollState() } -> std::convertible_to<bool>; }) {
            return static_cast<bool>(actor->IsInRagdollState());
        }
        return false;
    }
    template<class Actor, class LifeState>
    bool IsUnsafeLifeState(Actor* actor, LifeState aliveState, LifeState restrainedState)
    {
        if (!actor) return false;
        if (const auto state = actor->AsActorState()) {
            if constexpr (requires { state->GetLifeState(); }) {
                const auto current = state->GetLifeState();
                // Allow kAlive and kRestrained (e.g. bound prisoners); defer dying/bleedout/reanimate/recycle/unconscious.
                return current != aliveState && current != restrainedState;
            }
        }
        return false;
    }
    template<class Actor, class LifeState>
    bool IsLifeState(Actor* actor, LifeState expected)
    {
        if (!actor) return false;
        if (const auto state = actor->AsActorState()) {
            if constexpr (requires { state->GetLifeState(); }) {
                return state->GetLifeState() == expected;
            }
        }
        return false;
    }
    template<class Actor>
    bool IsInKillMove(Actor* actor)
    {
        if (!actor) return false;
        if constexpr (requires(Actor* a) { { a->IsInKillMove() } -> std::convertible_to<bool>; }) {
            return static_cast<bool>(actor->IsInKillMove());
        }
        return false;
    }
    template<class Actor>
    bool IsOnMount(Actor* actor)
    {
        if (!actor) return false;
        if constexpr (requires(Actor* a) { { a->IsOnMount() } -> std::convertible_to<bool>; }) {
            return static_cast<bool>(actor->IsOnMount());
        }
        return false;
    }
    template<class Actor>
    bool IsGhost(Actor* actor)
    {
        if (!actor) return false;
        if constexpr (requires(Actor* a) { { a->IsGhost() } -> std::convertible_to<bool>; }) {
            return static_cast<bool>(actor->IsGhost());
        }
        return false;
    }
    template<class Actor>
    std::uint16_t GetActorLevel(Actor* actor)
    {
        if (!actor) return 1;
        if constexpr (requires(Actor* a) { { a->GetLevel() } -> std::convertible_to<std::uint16_t>; }) {
            return static_cast<std::uint16_t>(actor->GetLevel());
        }
        return 1;
    }
    template<class Actor, class ActorValue>
    float GetActorValue(Actor* actor, ActorValue av)
    {
        if (!actor) return 0.0f;
        const auto owner = actor->AsActorValueOwner();
        return owner ? owner->GetActorValue(av) : 0.0f;
    }
    template<class Armor>
    std::uint32_t GetSlotMaskValue(Armor* armor)
    {
        if (!armor) return 0u;
        if constexpr (requires(Armor* a) { { a->GetSlotMask().underlying() } -> std::convertible_to<std::uint32_t>; }) {
            return static_cast<std::uint32_t>(armor->GetSlotMask().underlying());
        } else if constexpr (requires(Armor* a) { static_cast<std::uint32_t>(a->GetSlotMask()); }) {
            return static_cast<std::uint32_t>(armor->GetSlotMask());
        }
        return 0u;
    }
    template<class Armor>
    bool IsPlayable(Armor* armor)
    {
        if (!armor) return false;
        if constexpr (requires(Armor* a) { { a->GetPlayable() } -> std::convertible_to<bool>; }) {
            return static_cast<bool>(armor->GetPlayable());
        }
        return true;
    }
    template<class Armor>
    float GetArmorRatingValue(Armor* armor)
    {
        if (!armor) return 0.0f;
        if constexpr (requires(Armor* a) { { a->GetArmorRating() } -> std::convertible_to<float>; }) {
            return static_cast<float>(armor->GetArmorRating());
        } else if constexpr (requires(Armor* a) { { a->armorRating } -> std::convertible_to<float>; }) {
            return static_cast<float>(armor->armorRating);
        }
        return 0.0f;
    }
    template<class Armor>
    std::int32_t GetGoldValueSafe(Armor* armor)
    {
        if (!armor) return 0;
        if constexpr (requires(Armor* a) { { a->GetGoldValue() } -> std::convertible_to<std::int32_t>; }) {
            return static_cast<std::int32_t>(armor->GetGoldValue());
        } else if constexpr (requires(Armor* a) { { a->value } -> std::convertible_to<std::int32_t>; }) {
            return static_cast<std::int32_t>(armor->value);
        }
        return 0;
    }
    template<class LevList>
    std::uint8_t GetLeveledChanceNone(LevList* lev)
    {
        if (!lev) return 0;
        if constexpr (requires(LevList* l) { { l->chanceNone } -> std::convertible_to<int>; }) {
            const int value = static_cast<int>(lev->chanceNone);
            return value > 0 ? static_cast<std::uint8_t>(value) : 0u;
        }
        return 0;
    }
    template<class EquipManager, class Actor, class Armor, class Extra>
    bool UnequipObjectSafe(
        EquipManager* manager,
        Actor* actor,
        Armor* armor,
        Extra* extraData,
        bool queueEquip,
        bool forceEquip,
        bool playSounds,
        bool applyNow)
    {
        if (!manager || !actor || !armor) return false;
        using Ret = decltype(manager->UnequipObject(actor, armor, extraData, 1, nullptr, queueEquip, forceEquip, playSounds, applyNow));
        if constexpr (std::is_void_v<Ret>) {
            manager->UnequipObject(actor, armor, extraData, 1, nullptr, queueEquip, forceEquip, playSounds, applyNow);
            return true;
        } else {
            return static_cast<bool>(manager->UnequipObject(actor, armor, extraData, 1, nullptr, queueEquip, forceEquip, playSounds, applyNow));
        }
    }
    template<class Node, class Name>
    Node* FindChildByName(Node* root, const Name& name)
    {
        if (!root) return nullptr;
        if constexpr (requires(Node* n, const Name& nm) { n->GetObjectByName(nm); }) {
            return root->GetObjectByName(name);
        }
        return nullptr;
    }
    template<class Node>
    bool IsNodeCulled(Node* node)
    {
        if (!node) return false;
        if constexpr (requires(Node* n) { { n->GetAppCulled() } -> std::convertible_to<bool>; }) {
            return static_cast<bool>(node->GetAppCulled());
        } else if constexpr (requires(Node* n) { n->GetFlags(); Node::Flag::kHidden; }) {
            return node->GetFlags().any(Node::Flag::kHidden);
        } else if constexpr (requires(Node* n) { n->flags; Node::Flag::kHidden; }) {
            return node->flags.any(Node::Flag::kHidden);
        }
        return false;
    }
    template<class Node>
    bool UncullNode(Node* node)
    {
        if (!node || !IsNodeCulled(node)) return false;
        if constexpr (requires(Node* n) { n->SetAppCulled(false); }) {
            node->SetAppCulled(false);
            return true;
        } else if constexpr (requires(Node* n) { n->GetFlags().reset(Node::Flag::kHidden); }) {
            node->GetFlags().reset(Node::Flag::kHidden);
            return true;
        } else if constexpr (requires(Node* n) { n->flags.reset(Node::Flag::kHidden); }) {
            node->flags.reset(Node::Flag::kHidden);
            return true;
        }
        return false;
    }
    template<class Node>
    bool IsNodeZeroScale(Node* node, float minScale)
    {
        if (!node) return false;
        if constexpr (requires(Node* n) { { n->local.scale } -> std::convertible_to<float>; }) {
            const float s = static_cast<float>(node->local.scale);
            return !std::isfinite(s) || s <= minScale;
        }
        return false;
    }
    template<class Node, class StopNode>
    bool HasCollapsedAncestorBone(Node* node, const StopNode* stopAt, float minScale)
    {
        if (!node) return false;
        if constexpr (requires(Node* n) { n->parent; }) {
            auto* cur = node->parent;
            for (int hops = 0; cur && cur != stopAt && hops < 8; ++hops) {
                if (IsNodeZeroScale(cur, minScale)) return true;
                cur = cur->parent;
            }
        }
        return false;
    }
    template<class Node, class StopNode>
    bool RepairCollapsedAncestorBones(Node* node, const StopNode* stopAt, float minScale)
    {
        if (!node) return false;
        bool touched = false;
        if constexpr (requires(Node* n) { n->parent; n->local.scale = 1.0f; }) {
            auto* cur = node->parent;
            for (int hops = 0; cur && cur != stopAt && hops < 8; ++hops) {
                if (IsNodeZeroScale(cur, minScale)) {
                    cur->local.scale = 1.0f;
                    touched = true;
                }
                cur = cur->parent;
            }
        }
        return touched;
    }
    template<class Node, class StopNode>
    bool HasCulledAncestorNode(Node* node, const StopNode* stopAt)
    {
        if (!node) return false;
        if constexpr (requires(Node* n) { n->parent; }) {
            auto* cur = node->parent;
            for (int hops = 0; cur && cur != stopAt && hops < 8; ++hops) {
                if (IsNodeCulled(cur)) return true;
                cur = cur->parent;
            }
        }
        return false;
    }
    template<class Node, class StopNode>
    bool UncullAncestorNodes(Node* node, const StopNode* stopAt)
    {
        if (!node) return false;
        bool touched = false;
        if constexpr (requires(Node* n) { n->parent; }) {
            auto* cur = node->parent;
            for (int hops = 0; cur && cur != stopAt && hops < 8; ++hops) {
                touched |= UncullNode(cur);
                cur = cur->parent;
            }
        }
        return touched;
    }
    template<class Node, class UpdateData>
    void UpdateNodeTransform(Node* node)
    {
        if (!node) return;
        if constexpr (requires(Node* n, UpdateData& data) { n->Update(data); }) {
            UpdateData data{};
            node->Update(data);
        }
    }
    template<class Node>
    void InspectSubtreeVisibilityImpl(Node* node, float minScale, int depth, bool ancestorCulled, bool ancestorZeroScale, SubtreeVisibility& out)
    {
        if (!node || depth > 4) return;
        const bool culled = ancestorCulled || IsNodeCulled(node);
        const bool zeroScale = ancestorZeroScale || IsNodeZeroScale(node, minScale);

        if constexpr (requires(Node* n) { n->AsGeometry(); }) {
            if (node->AsGeometry()) {
                ++out.totalGeometries;
                if (culled) ++out.culledGeometries;
                if (zeroScale) ++out.zeroScaleGeometries;
                return;
            }
        }
        if constexpr (requires(Node* n) { n->AsNode()->GetChildren(); }) {
            if (const auto niNode = node->AsNode()) {
                for (const auto& child : niNode->GetChildren()) {
                    if (child) {
                        InspectSubtreeVisibilityImpl(child.get(), minScale, depth + 1, culled, zeroScale, out);
                    }
                }
            }
        }
    }
    template<class Node>
    SubtreeVisibility InspectSubtreeVisibility(Node* node, float minScale)
    {
        SubtreeVisibility out{};
        if (!node) return out;
        InspectSubtreeVisibilityImpl(node, minScale, 0, false, false, out);
        return out;
    }
    template<class Node>
    bool RepairSubtreeVisibilityImpl(Node* node, float minScale, bool repairZeroScale, int depth)
    {
        if (!node || depth > 4) return false;
        bool touched = UncullNode(node);

        if constexpr (requires(Node* n) { n->AsGeometry(); }) {
            if (node->AsGeometry()) {
                if (repairZeroScale && IsNodeZeroScale(node, minScale)) {
                    node->local.scale = 1.0f;
                    touched = true;
                }
                return touched;
            }
        }
        if (repairZeroScale && depth == 0 && IsNodeZeroScale(node, minScale)) {
            node->local.scale = 1.0f;
            touched = true;
        }
        if constexpr (requires(Node* n) { n->AsNode()->GetChildren(); }) {
            if (const auto niNode = node->AsNode()) {
                for (const auto& child : niNode->GetChildren()) {
                    if (child) {
                        touched |= RepairSubtreeVisibilityImpl(child.get(), minScale, repairZeroScale, depth + 1);
                    }
                }
            }
        }
        return touched;
    }
    template<class Node>
    bool RepairSubtreeVisibility(Node* node, float minScale, bool repairZeroScale)
    {
        if (!node) return false;
        return RepairSubtreeVisibilityImpl(node, minScale, repairZeroScale, 0);
    }
    template<class Actor>
    float GetActorAlpha(Actor* actor)
    {
        if (!actor) return 1.0f;
        float best = 1.0f;
        const auto consider = [&](float current) {
            if (std::isfinite(current) && current >= 0.0f) {
                best = std::min(best, current);
            }
        };

        // 1. Multi-runtime safe BSFadeNode::GetFadeRuntimeData().currentFade (SE/AE/VR)
        if (const auto root = actor->Get3D()) {
            if constexpr (requires(decltype(root) n) {
                { n->AsFadeNode()->GetFadeRuntimeData().currentFade } -> std::convertible_to<float>;
            }) {
                if (const auto fade = root->AsFadeNode()) {
                    consider(static_cast<float>(fade->GetFadeRuntimeData().currentFade));
                }
            } else if constexpr (requires(decltype(root) n) {
                { n->AsFadeNode()->currentFade } -> std::convertible_to<float>;
            }) {
                if (const auto fade = root->AsFadeNode()) {
                    consider(static_cast<float>(fade->currentFade));
                }
            }
        }

        // 2. HighProcessData::fadeAlpha (actual engine target of Actor::SetAlpha / fade scripts)
        if constexpr (requires(Actor* a) {
            { a->GetActorRuntimeData().currentProcess->high->fadeAlpha } -> std::convertible_to<float>;
        }) {
            if (const auto proc = actor->GetActorRuntimeData().currentProcess; proc && proc->high) {
                consider(static_cast<float>(proc->high->fadeAlpha));
            }
        }

        // 3. Direct Actor::GetAlpha fallback if provided by runtime headers
        if constexpr (requires(Actor* a) { { a->GetAlpha() } -> std::convertible_to<float>; }) {
            consider(static_cast<float>(actor->GetAlpha()));
        }

        return best;
    }
    template<class Actor>
    bool ResetActorAlpha(Actor* actor)
    {
        if (!actor) return false;
        bool touched = false;

        if constexpr (requires(Actor* a) { a->SetAlpha(1.0f); }) {
            actor->SetAlpha(1.0f);
            touched = true;
        }
        if constexpr (requires(Actor* a) { a->GetActorRuntimeData().currentProcess->high->fadeAlpha = 1.0f; }) {
            if (const auto proc = actor->GetActorRuntimeData().currentProcess; proc && proc->high) {
                if (!std::isfinite(proc->high->fadeAlpha) || proc->high->fadeAlpha < 0.95f) {
                    proc->high->fadeAlpha = 1.0f;
                    touched = true;
                }
            }
        }
        if (const auto root = actor->Get3D()) {
            if constexpr (requires(decltype(root) n) { n->AsFadeNode()->GetFadeRuntimeData().currentFade = 1.0f; }) {
                if (const auto fade = root->AsFadeNode()) {
                    auto& fadeVal = fade->GetFadeRuntimeData().currentFade;
                    if (!std::isfinite(fadeVal) || fadeVal < 0.95f) {
                        fadeVal = 1.0f;
                        touched = true;
                    }
                }
            } else if constexpr (requires(decltype(root) n) { n->AsFadeNode()->currentFade = 1.0f; }) {
                if (const auto fade = root->AsFadeNode()) {
                    if (!std::isfinite(fade->currentFade) || fade->currentFade < 0.95f) {
                        fade->currentFade = 1.0f;
                        touched = true;
                    }
                }
            }
        }
        return touched;
    }
    template<class Actor>
    bool DeepReset3D(Actor* actor)
    {
        if (!actor) return false;
        // Pass updateWeight=false to preserve OBody/RaceMenu body morphs and prevent neck seams.
        if constexpr (requires(Actor* a) { a->DoReset3D(false); }) {
            actor->DoReset3D(false);
            return true;
        } else if constexpr (requires(Actor* a) { a->QueueNiNodeUpdate(false); }) {
            actor->QueueNiNodeUpdate(false);
            return true;
        } else {
            actor->Update3DModel();
            return false;
        }
    }
}
