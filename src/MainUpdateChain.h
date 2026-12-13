// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>

namespace NPCFix::MainUpdateChain
{
    struct Plan
    {
        std::array<std::uint8_t, 6> bytes{};
        std::size_t width{};
        std::uintptr_t previous{};
        std::size_t relays{};
    };

    inline std::uintptr_t RelativeTarget(std::uintptr_t instruction, std::size_t width, const std::uint8_t* displacement)
    {
        constexpr auto maximum = (std::numeric_limits<std::uintptr_t>::max)();
        std::int32_t offset{};
        std::memcpy(&offset, displacement, sizeof(offset));
        if (instruction > maximum - width) return 0;
        const auto next = instruction + width;
        if (offset < 0) {
            const auto distance = static_cast<std::uintptr_t>(-static_cast<std::int64_t>(offset));
            return distance <= next ? next - distance : 0;
        }
        const auto distance = static_cast<std::uintptr_t>(offset);
        return distance <= maximum - next ? next + distance : 0;
    }

    template <class Read>
    std::uintptr_t IndirectTarget(Read& read, std::uintptr_t slot)
    {
        std::uintptr_t target{};
        std::array<std::uint8_t, sizeof(target)> bytes{};
        if (!slot || !read(slot, bytes, false)) return 0;
        std::memcpy(&target, bytes.data(), sizeof(target));
        return target;
    }

    template <class Read>
    std::optional<Plan> Inspect(std::uintptr_t site, std::uintptr_t ownHook, Read&& read)
    {
        Plan plan;
        auto opcode = std::span(plan.bytes).first(1);
        if (!read(site, opcode, true)) return {};
        if (plan.bytes[0] == 0xE8) {
            plan.width = 5;
            if (!read(site, std::span(plan.bytes).first(5), true) || plan.bytes[0] != 0xE8) return {};
            plan.previous = RelativeTarget(site, 5, plan.bytes.data() + 1);
        } else if (plan.bytes[0] == 0xFF) {
            plan.width = 6;
            if (!read(site, plan.bytes, true) || plan.bytes[0] != 0xFF || plan.bytes[1] != 0x15) return {};
            plan.previous = IndirectTarget(read, RelativeTarget(site, 6, plan.bytes.data() + 2));
        } else {
            return {};
        }

        // Check common tail-jump relays, but retain the actual prior entry so
        // the original hook owns its routing and receives the original call.
        std::array<std::uintptr_t, 16> visited{};
        auto target = plan.previous;
        for (auto& entry : visited) {
            if (!target || target == ownHook || (target >= site && target - site <= plan.width) ||
                std::find(visited.begin(), visited.end(), target) != visited.end()) return {};
            entry = target;
            std::array<std::uint8_t, 6> bytes{};
            if (!read(target, std::span(bytes).first(1), true)) return {};
            if (bytes[0] == 0xE9) {
                if (!read(target, std::span(bytes).first(5), true)) return {};
                target = RelativeTarget(target, 5, bytes.data() + 1);
            } else if (bytes[0] == 0xFF) {
                if (!read(target, std::span(bytes).first(2), true)) return {};
                if (bytes[1] != 0x25) return plan;
                if (!read(target, bytes, true)) return {};
                target = IndirectTarget(read, RelativeTarget(target, 6, bytes.data() + 2));
            } else {
                return plan;
            }
            ++plan.relays;
        }
        return {};
    }
}
