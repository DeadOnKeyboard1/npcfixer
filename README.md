# NPC Fixer

Native SKSE64 plugin for Skyrim SE / AE / VR that automatically detects and repairs naked, invisible, headless, and 3D-desynced NPCs with zero-allocation inventory checks and full framework protection.

---

![Platform](https://img.shields.io/badge/PLATFORM-WINDOWS-808080?style=for-the-badge&labelColor=555555)
![Skyrim](https://img.shields.io/badge/SKYRIM-1.7.104.0-008ec8?style=for-the-badge&labelColor=555555)
![Edition](https://img.shields.io/badge/EDITION-AE-005a8c?style=for-the-badge&labelColor=555555)
![SKSE](https://img.shields.io/badge/SKSE-2.3.1-e06c38?style=for-the-badge&labelColor=555555)
![License](https://img.shields.io/badge/LICENSE-GPL--3.0--OR--LATER-89c403?style=for-the-badge&labelColor=555555)

## Overview

**NPC Fixer** (`NakedNPCFix.dll`) is a pure C++23 / CommonLibSSE-NG SKSE plugin (no ESP/ESL/BSA) that repairs naked NPCs, invisible actors, missing heads, collapsed skeleton bones, stuck alpha fade, and inventory-to-3D biped desyncs in real time without disrupting active gameplay, quests, or modded outfit frameworks.

## Key Features

- **Naked NPC & Accessory Restoration:** Restores missing torso clothing (`Slot 32`) as well as unworn gloves and boots (`Slots 33 / 37`) from the actor's inventory first, then falls back to `defaultOutfit` / `sleepOutfit` (resolving nested `TESLevItem` lists by actor level, sex, and multi-step `armorParentRace` chains).
- **Invisible NPC, Face & Skeleton Repair:** Detects and repairs `Missing3D`, `MissingBiped`, `MissingFace` (with multi-slot closed-helmet awareness), missing `partClone` geometry, `BipedDesync`, stuck `ZeroAlpha` fade, culled subtrees/ancestor nodes, and zero-scaled root or intermediate skeleton bones (`NPC` / `NPC Root [Root]`).
- **Stuck `ExtraCannotWear` & Broken-Armor Recovery:** Safely clears leftover `kCannotWear` flags on unworn playable non-DD clothing left by interrupted strip scripts, and unequips race/sex-mismatched armor pieces that have no valid mesh—without ever applying `forceEquip` locks.
- **Escalating, Morph-Safe 3D Rebuild:** Uses flicker-free direct node/alpha fixes or standard equips first, verifies after `1.5s`, and only escalates persistent/structural faults to `Update3DModel` or `DoReset3D(false)` (preserving OBody/RaceMenu morphs, throttled to at most one deep reset per frame).
- **Ghost Corpse Support:** Rebuilds missing 3D/body models on loaded corpses (`bFixCorpseModels=1`) with optional opt-in redressing (`bDressCorpses=0`). Ash piles (`kAshPileRef`) and severed heads are untouched.
- **Modular 2-Piece Outfit Support:** Respects modular chest (`Slots 46 / 56`) and pelvis (`Slots 49 / 52`) outfits (e.g., TAWOBA / TEWOBA) and restores stripped modular pieces when no Slot-32 armor exists.
- **High-Performance Architecture:** Chaining `MainUpdate` hook with a strict `2 ms` per-frame budget, thread-safe event inbox (`TESObjectLoadedEvent`, `TESContainerChangedEvent`, `TESEquipEvent`, `ModCallbackEvent`), zero-allocation armor inspection (`TESContainer` + `InventoryChanges`), and a clean-state cache.
- **Live UI & Console Tools:** Optional **SKSE Menu Framework 3** integration (`NPC Fixer` -> `Settings` / `Status and tools`) plus `fixnpcs` (`fnp`) console commands.

## Compatibility & Protection Guards

- **OStim & SexLab:** Tracks active scenes and post-scene redressing windows via mod callbacks, animation graph variables, and ESL-safe faction lookups (`OStimExcitementFaction` / `SexLabAnimatingFaction`).
- **Bathing in Skyrim Renewed:** Detects active bathing spells/effects and enforces a configurable post-bath grace period (`fBathingGrace`).
- **Devious Devices:** Never equips/unequips Devious Devices items (`bProtectDeviousDevices=1`) and skips hand slots during heavy bondage.
- **Gameplay Safety:** Defers repairs during combat, active player dialogue, killmoves, ragdoll/knockdown, and dying/bleedout/reanimate/unconscious states; respects sleep/bed transitions and furniture/mount states; excludes non-humanoids, mannequins, Werewolves, and Vampire Lords.

## Building from Source

### Requirements
- Visual Studio 2022+ (MSVC x64, C++23)
- CMake 3.24+ & Ninja
- CommonLibSSE-NG & vcpkg (`spdlog`, `directxtk`)
- SKSE Menu Framework 3 API headers

### Build
Run `build.bat` from the repository root (or `build.bat clean` for a full rebuild):
```bat
build.bat
```
This builds `NakedNPCFix.dll`, runs all 229 automated policy regression tests (`NPCFixPolicyTests`), and packages a ready-to-install release archive (including `Docs/NPCFixer/LICENSE.txt` and `THIRD_PARTY_NOTICES.txt`) into `dist/`.

## Console Commands & Logging

- `fixnpcs` / `fnp`: Triggers an immediate manual scan of nearby NPCs (plus full per-armor diagnostics for the console-selected NPC).
- Logs are written to `Documents\My Games\Skyrim Special Edition\SKSE\NPCFixer.log`.

## License & Third-Party Notices

This project is licensed under **GNU General Public License v3.0 or later (GPL-3.0-or-later)** — see [LICENSE](LICENSE) for the full text. Corresponding source code for all distributed releases is published in this repository.

Based on the original **NPC Fixer** concept by *arifkulpu*.

Only the third-party components actually linked or compiled into `NakedNPCFix.dll` are listed below (full notices in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt)):

| Component | License | Usage |
| --- | --- | --- |
| [CommonLibSSE-NG](https://github.com/alandtse/CommonLibSSE-NG) (v16.7.0) | GPL-3.0-or-later + Modding & Linking Exceptions | Core SKSE64 / Skyrim RE static library |
| [SKSE Menu Framework 3 API](https://github.com/QTR-Modding/SKSE-Menu-Framework-3-API) | LGPL-2.1 | Optional in-game UI consumer header |
| [MinHook / HDE64](https://github.com/TsudaKageyu/minhook) (v1.3.4) | BSD-2-Clause | x64 instruction length decoder via CommonLibSSE-NG |
| [spdlog](https://github.com/gabime/spdlog) | MIT | File logging |
| [{fmt}](https://github.com/fmtlib/fmt) | MIT | String formatting via spdlog |
| [DirectXTK / DirectXMath](https://github.com/microsoft/DirectXTK) | MIT | Math & utility headers via CommonLibSSE-NG |
