// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#pragma once

namespace VisibilityFixer
{
    struct IntegrationStatus {
        bool dataReady{}, ostimLoaded{}, sexlabLoaded{}, bathingLoaded{};
        bool ostimGuardReady{}, sexlabGuardReady{}, bathingGuardReady{};
    };
    bool Install();
    bool ProcessFixes(bool a_force = false);
    bool RequestScanFromMenu();
    IntegrationStatus GetIntegrationStatus();
    void ClearFixedActors();
    void SetGameActive(bool a_active);
}
