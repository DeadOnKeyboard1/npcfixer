// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 NPC Fixer Contributors (based on original NPC Fixer by arifkulpu)

#include "FixPolicy.h"
#include "Configuration.h"
#include "SettingsIO.h"
#include "ActorAccess.h"
#include "MainUpdateChain.h"
#include <fstream>
#include <map>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <barrier>
#include <thread>

int checks{};
void Require(bool value, const char* message) { ++checks; if (!value) throw std::runtime_error(message); }
void CheckHookChains()
{
    using NPCFix::MainUpdateChain::Inspect;
    constexpr std::uintptr_t site = 0x140, native = 0x100, relay = 0x180, nextRelay = 0x1A0, ownHook = 0x1E0;
    constexpr std::uintptr_t callSlot = 0x240, relaySlot = 0x248;
    std::array<std::uint8_t, 0x100> code{};
    std::array<std::uint8_t, 0x20> data{};
    const auto readMemory = [&](std::uintptr_t address, std::span<std::uint8_t> out, bool executable) {
        if (address >= native && address < native + code.size() && out.size() <= native + code.size() - address) {
            std::copy_n(code.begin() + (address - native), out.size(), out.begin());
            return true;
        }
        if (!executable && address >= callSlot && address < callSlot + data.size() && out.size() <= callSlot + data.size() - address) {
            std::copy_n(data.begin() + (address - callSlot), out.size(), out.begin());
            return true;
        }
        return false;
    };
    const auto branch = [&](std::uintptr_t address, std::uintptr_t target, std::uint8_t opcode, std::uint8_t modrm = 0) {
        auto* bytes = code.data() + (address - native);
        bytes[0] = opcode;
        if (modrm) bytes[1] = modrm;
        const std::size_t width = modrm ? 6 : 5;
        const auto displacement = static_cast<std::int32_t>(static_cast<std::intptr_t>(target) - static_cast<std::intptr_t>(address + width));
        std::memcpy(bytes + width - sizeof(displacement), &displacement, sizeof(displacement));
    };
    const auto putSlot = [&](std::uintptr_t slot, std::uintptr_t target) {
        std::memcpy(data.data() + (slot - callSlot), &target, sizeof(target));
    };
    code[0] = 0x48; // a normal executable function entry
    branch(site, native, 0xE8);
    const auto direct = Inspect(site, ownHook, readMemory);
    Require(direct && direct->width == 5 && direct->previous == native && direct->relays == 0,
        "Original rel32 call or its backward displacement was decoded incorrectly");
    branch(site, relay, 0xE8);
    branch(relay, nextRelay, 0xE9);
    branch(nextRelay, relaySlot, 0xFF, 0x25);
    putSlot(relaySlot, native);
    const auto chained = Inspect(site, ownHook, readMemory);
    Require(chained && chained->width == 5 && chained->previous == relay && chained->relays == 2,
        "Chaining flattened or lost the entry of the previously installed hook");
    branch(site, callSlot, 0xFF, 0x15);
    putSlot(callSlot, relay);
    const auto indirect = Inspect(site, ownHook, readMemory);
    Require(indirect && indirect->width == 6 && indirect->previous == relay && indirect->relays == 2,
        "An indirect call must retain its width and use its callee rather than its data slot");
    putSlot(relaySlot, relay);
    Require(!Inspect(site, ownHook, readMemory), "A cyclic foreign relay chain was accepted");
    putSlot(relaySlot, ownHook);
    Require(!Inspect(site, ownHook, readMemory), "A relay back to NPC Fixer was accepted");
    putSlot(relaySlot, site + 6);
    Require(!Inspect(site, ownHook, readMemory), "The continuation was mistaken for a callable predecessor");
    putSlot(callSlot, 0);
    Require(!Inspect(site, ownHook, readMemory), "A null pointer slot was accepted");
    branch(site, 0x300, 0xFF, 0x15);
    Require(!Inspect(site, ownHook, readMemory), "An unreadable pointer slot was accepted");
    branch(site, relaySlot, 0xE8);
    Require(!Inspect(site, ownHook, readMemory), "Non-executable target data was accepted as code");
    branch(site, relay, 0xE9);
    Require(!Inspect(site, ownHook, readMemory), "A jump at the call site was converted into a call");
    branch(site, callSlot, 0xFF, 0x25);
    Require(!Inspect(site, ownHook, readMemory), "An indirect jump at the call site was converted into a call");
    code.back() = 0xE8;
    Require(!Inspect(native + code.size() - 1, ownHook, readMemory), "A truncated call site was accepted");
}
int Run()
{
    using namespace FixPolicy;
    CheckHookChains();
    // Deliberately give the implicit bases conflicting implementations. Only
    // the engine/runtime accessor's separate subobject is valid for the actor.
    struct WrongBases {
        bool HasMagicEffect(int*) { throw std::runtime_error("Implicit MagicTarget conversion used"); }
        int GetSitSleepState() { throw std::runtime_error("Implicit ActorState conversion used"); }
    };
    struct MagicTarget { int* active{}; bool HasMagicEffect(int* effect) { return effect == active; } };
    struct ActorState { int sleep{}; int GetSitSleepState() const { return sleep; } };
    struct Actor : WrongBases {
        MagicTarget target; ActorState state;
        bool hasTarget{true}, hasState{true};
        unsigned savedDialogueTarget{99};
        unsigned GetHandle() const { return 55; }
        MagicTarget* GetMagicTarget() { return hasTarget ? &target : nullptr; }
        ActorState* AsActorState() { return hasState ? &state : nullptr; }
    };
    Actor actor;
    int activeEffect{}, otherEffect{};
    actor.target.active = &activeEffect;
    Require(NPCFix::ActorAccess::HasEffect(&actor, &activeEffect), "Bathing protection ignored the runtime magic target");
    Require(!NPCFix::ActorAccess::HasEffect(&actor, &otherEffect), "Unrelated effect triggered bathing protection");
    actor.hasTarget = false;
    Require(!NPCFix::ActorAccess::HasEffect(&actor, &activeEffect), "Missing magic target caused an unsafe call");
    Require(!NPCFix::ActorAccess::HasEffect(static_cast<Actor*>(nullptr), &activeEffect) &&
            !NPCFix::ActorAccess::HasEffect(&actor, static_cast<int*>(nullptr)), "Null actor/effect was dereferenced");
    actor.state.sleep = 3;
    Require(NPCFix::ActorAccess::HasSitSleepState(&actor, 3), "Sleep-state check used a compile-time base offset");
    Require(!NPCFix::ActorAccess::HasSitSleepState(&actor, 0), "Different sleep state matched");
    actor.hasState = false;
    Require(!NPCFix::ActorAccess::HasSitSleepState(&actor, 3) &&
            !NPCFix::ActorAccess::HasSitSleepState(static_cast<Actor*>(nullptr), 3), "Missing actor state was dereferenced");
    struct Topics {
        bool menuOpen{};
        unsigned speaker{55};
        bool IsCurrentSpeaker(unsigned handle) const { return menuOpen && speaker == handle; }
    } topics;
    Require(actor.savedDialogueTarget != 0 && !NPCFix::ActorAccess::IsCurrentDialogueSpeaker(&actor, &topics),
        "Remembered dialogue target excluded an idle NPC");
    topics.menuOpen = true;
    Require(NPCFix::ActorAccess::IsCurrentDialogueSpeaker(&actor, &topics), "Active dialogue participant lost protection");
    topics.speaker = 56;
    Require(!NPCFix::ActorAccess::IsCurrentDialogueSpeaker(&actor, &topics), "Another NPC's dialogue blocked this actor");
    topics.speaker = 55; topics.menuOpen = false;
    Require(!NPCFix::ActorAccess::IsCurrentDialogueSpeaker(&actor, &topics), "Closed dialogue retained a permanent repair exclusion");
    Require(!NPCFix::ActorAccess::IsCurrentDialogueSpeaker(static_cast<Actor*>(nullptr), &topics) &&
        !NPCFix::ActorAccess::IsCurrentDialogueSpeaker(&actor, static_cast<Topics*>(nullptr)), "Missing dialogue state was dereferenced");
    Require(Number(" 2.5 ", 5, 1, 100) == 2.5, "Fractional setting lost");
    for (const auto invalid : {"", " ", "NaN", "inf", "1foo", "1e9999"})
        Require(Number(invalid, 5, 1, 100) == 5, "Malformed setting accepted");
    Require(Number("-50", 5, 1, 100) == 1 && Number("500", 5, 1, 100) == 100, "Setting bounds lost");
    Require(Flag("1", false) && !Flag("0", true) && Flag(" 1.0 ", false), "Valid boolean settings changed");
    for (const auto invalidFlag : {"-1", "2", "0.5", "NaN", "inf", "true", "1foo", ""})
        Require(Flag(invalidFlag, true) && !Flag(invalidFlag, false), "Invalid boolean value silently changed its safe default");
    Require(ThreadID("0") == 0 && !ThreadID("-1") && !ThreadID("0x01") && !ThreadID("16777216"), "Bad thread ID parsing");
    Scenes scenes;
    scenes.Event("ostim_thread_start", "", 0, 0);
    scenes.Event("ostim_thread_start", "", 0, 1);
    scenes.Event("ostim_thread_end", "", 0, 2);
    Require(!scenes.Active() && scenes.Protected(21) && !scenes.Protected(22), "Duplicate OStim start leaked protection");
    scenes.Event("ostim_thread_start", "", 0, 30);
    scenes.Event("ostim_thread_start", "", 1, 30);
    scenes.Event("ostim_start", "", 0, 30);
    scenes.Event("ostim_end", "", 0, 31);
    scenes.Event("ostim_thread_end", "", 0, 31);
    Require(scenes.Active(), "Main-thread end released background scene");
    scenes.Event("ostim_thread_end", "", 1, 32);
    Require(!scenes.Active(), "Background thread failed to end");
    scenes.Reset();
    scenes.Event("animationstart", "0", 0, 0);
    scenes.Event("animationstart", "5", 0, 0);
    scenes.Event("animationend", "0", 0, 1);
    Require(scenes.Active(), "SexLab IDs were read from numArg rather than strArg");
    scenes.Event("animationend", "5", 0, 2);
    Require(!scenes.Active() && !scenes.Protected(47), "SexLab protection failed to expire");
    Require(!scenes.Event("ostim_input_start", "", 0, 100) && !scenes.Protected(100), "Unrelated OStim event counted as scene start");
    scenes.Event("hookstageend", "", 0, 100);
    Require(scenes.Protected(159) && !scenes.Protected(160), "Legacy hook caused permanent lockout");
    scenes.Event("ostim_thread_start", "", std::numeric_limits<float>::quiet_NaN(), 200);
    Require(!scenes.Active(), "NaN thread accepted");
    scenes.Reset();
    Require(!scenes.Protected(0), "Load reset retained grace timer");
    Require(Scenes::Recognized("ostim_thread_start") && !Scenes::Recognized("ostim_input_start"), "Event recognition mutated scene classification");
    scenes.Event("ostim_thread_start", "", 4, 0);
    scenes.Event("ostim_thread_end", "", 4, 1);
    scenes.Event("ostim_thread_scenechanged", "", 4, 2);
    Require(!scenes.Active() && !scenes.Protected(22), "Late OStim change resurrected an ended thread");
    scenes.Reset();
    scenes.Event("animationstart", "7", 0, 0);
    scenes.Event("animationend", "7", 0, 1);
    scenes.Event("stagestart", "7", 0, 2);
    scenes.Event("animationchange", "7", 0, 3);
    Require(!scenes.Active() && !scenes.Protected(63), "Late SexLab stage resurrected an ended thread");
    scenes.Reset();
    scenes.Event("ostim_thread_scenechanged", "", 6, 0);
    Require(scenes.Protected(19) && !scenes.Active() && !scenes.Protected(20), "Unknown thread needs only bounded recovery protection");

    ActorGuards guards;
    Require(!guards.Protected(1, 0, false, 0, false, false, false), "Unlocked SexLab rank zero was treated as active");
    Require(guards.Protected(1, 0, false, 1, false, false, false), "SexLab rank one must protect actor");
    Require(guards.Protected(2, 0, false, 2, false, false, false), "SexLab rank two must protect actor");
    Require(guards.Protected(1, 89, false, 0, false, false, false), "Post-scene actor grace lost");
    Require(!guards.Protected(1, 90, false, 0, false, false, false), "Repeated rank-zero checks extended grace forever");
    Require(guards.Protected(3, 0, true, -1, false, false, false), "OStim excitement rank zero must retain membership protection");
    Require(!guards.Protected(4, 1, false, -1, false, false, false), "Actor grace leaked to unrelated actor");
    Require(guards.Protected(0x10001, 2, true, -1, false, true, true) &&
        !guards.Protected(0x20001, 3, false, -1, false, false, false),
        "A replacement reference inherited the previous handle's scene grace");
    guards.Reset();
    Require(guards.Protected(1, 10, false, 0, false, false, true) && !guards.Protected(1, 11, false, 0, false, false, false), "Global grace renewed per-actor grace");
    guards.Prune(100);
    Require(!guards.Protected(1, 0, false, 0, false, false, false), "Expired guard survived pruning");
    guards.Reset();
    Require(guards.Protected(8, 0, false, -1, false, true, true), "Global active-scene short circuit lost protection");
    Require(guards.Protected(8, 89, false, -1, false, false, true) && !guards.Protected(8, 90, false, -1, false, false, false),
        "Global short-circuit grace renewed itself after the scene ended");
    guards.Reset();
    Require(!guards.Protected(1, 0, false, -1, false, true, true, true),
        "A known framework's scene excluded an unrelated NPC");
    Require(guards.Protected(2, 0, true, -1, false, true, true, true),
        "Targeted OStim protection lost a participant at rank zero");
    Require(guards.Protected(3, 0, false, 1, false, true, true, true),
        "Targeted SexLab protection lost an active participant");
    Require(guards.Protected(4, 0, false, -1, true, true, true, true),
        "Targeted protection ignored the actor's animation state");
    Require(guards.Protected(1, 1, false, -1, false, false, true, true),
        "Bounded post-scene redressing guard disappeared");
    Require(!guards.Protected(1, 45, false, -1, false, false, false, true),
        "An unrelated NPC inherited participant grace from the global scene");
    Require(guards.Protected(2, 89, false, -1, false, false, false, true) &&
            !guards.Protected(2, 90, false, -1, false, false, false, true),
        "Participant grace was removed or extended by unrelated actor checks");
    Require(guards.Protected(5, 100, false, -1, false, true, true, false),
        "Missing framework participant API lost conservative scene protection");

    scenes.Reset();
    scenes.Event("ostim_thread_start", "", 1, 0);
    Require(scenes.OStimActive() && !scenes.SexLabActive(), "OStim source classification failed");
    scenes.Event("animationstart", "4", 0, 1);
    scenes.Event("ostim_thread_end", "", 1, 2);
    Require(!scenes.OStimActive() && scenes.SexLabActive(), "Ending OStim removed a concurrent SexLab scene");
    scenes.Reset();
    Require(!scenes.OStimActive() && !scenes.SexLabActive(), "Framework source state survived load reset");

    BathingGuards bathing;
    Require(!bathing.Protected(10, 0, false, 20), "Absent bathing activity protected an unrelated actor");
    Require(bathing.Protected(10, 1, true, 20), "Bath start must cancel a pending repair");
    Require(!bathing.Protected(11, 1, false, 20), "A bath protected other actors");
    Require(bathing.Protected(10, 10, true, 20), "Long-running bath lost protection");
    Require(bathing.Protected(10, 29.99, false, 20), "Redressing grace ended early");
    Require(!bathing.Protected(10, 30, false, 20), "Repeated checks renewed post-bath grace forever");
    Require(!bathing.Protected(0x20001, 10, false, 20) && bathing.Protected(0x10001, 10, true, 20),
        "Bathing state leaked between reference lifetimes");
    Require(bathing.Protected(12, 40, true, 0) && !bathing.Protected(12, 40, false, 0), "Zero grace must still protect an active bath");
    bathing.Prune(100);
    Require(!bathing.Protected(10, 0, false, 20), "Expired bath state survived pruning");
    bathing.Protected(10, 100, true, 20);
    bathing.Reset();
    Require(!bathing.Protected(10, 101, false, 20), "Bathing state crossed a save-load boundary");
    bathing.Protected(20, 200, true, 20);
    bathing.AdjustGrace(20, 40);
    Require(bathing.Protected(20, 239, false, 40) && !bathing.Protected(20, 240, false, 40),
        "Increasing grace live did not preserve the last real bath observation");
    bathing.AdjustGrace(40, 5);
    Require(!bathing.Protected(20, 206, false, 5), "Decreasing grace live retained the old deadline");

    NPCFix::Configuration options;
    Require(!options.ignoreFollowers && options.AllowClothing(false) && !options.AllowClothing(true), "Living/corpse clothing defaults changed");
    options.dressCorpses = true;
    Require(options.AllowClothing(true), "Corpse clothing opt-in has no effect");
    options.fixNakedness = false;
    Require(!options.AllowClothing(true) && !options.AllowClothing(false), "Master clothing switch ignored on corpses");
    options.fixCorpseModels = false;
    Require(options.AllowModels(false) && !options.AllowModels(true), "Corpse model toggle affected living actors or was ignored");
    options.scanInterval = std::numeric_limits<double>::quiet_NaN();
    options.cooldown = -50; options.startupDelay = 999; options.bathingGrace = std::numeric_limits<double>::infinity();
    options.maxFixesPerFrame = -5; options.maxScansPerFrame = 999;
    options = options.Normalized();
    Require(options.scanInterval == 5 && options.cooldown == 0 && options.startupDelay == 300 && options.bathingGrace == 20 &&
        options.maxFixesPerFrame == 1 && options.maxScansPerFrame == 64, "Menu input bypassed numeric validation");

    NPCFix::ConfigurationStore store;
    NPCFix::Configuration presetA, presetB;
    presetA.scanInterval = 2; presetA.cooldown = 222;
    presetB.scanInterval = 3; presetB.cooldown = 333;
    store.Publish(presetA);
    std::atomic<bool> incoherent{};
    std::jthread reader([&] {
        for (int i=0; i<10000; ++i) {
            const auto value = store.Capture();
            if (!((value.scanInterval == 2 && value.cooldown == 222) || (value.scanInterval == 3 && value.cooldown == 333))) incoherent = true;
        }
    });
    for (int i=0; i<10000; ++i) store.Publish(i%2 ? presetA : presetB);
    reader.join();
    Require(!incoherent, "Render/main-thread settings snapshot was torn");

    const auto directory = std::filesystem::temp_directory_path() / (L"NPCFix-settings-\u00F6-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    Require(std::filesystem::create_directory(directory), "Could not create isolated INI test directory");
    const auto ini = directory / L"settings.ini";
    { std::ofstream file(ini); file << "; retained comment\n[Unrelated]\nKeep=example\n"; }
    options = {};
    options.scanInterval = 2.125; options.cooldown = 0.000000123456789;
    options.startupDelay = 0; options.bathingGrace = 123.75;
    options.fixHandsAndFeet = false; options.useDeep3DReset = false;
    options.respectModularOutfits = false; options.protectDeviousDevices = false;
    options.ignoreFollowers = true; options.dressCorpses = true; options.fixCorpseModels = false;
    options.protectBathingActors = false; options.verboseLogging = true; options.logFixes = false;
    options.maxFixesPerFrame = 15; options.maxScansPerFrame = 63;
    Require(NPCFix::SettingsIO::Save(ini, options), "INI save failed");
    NPCFix::Configuration loaded;
    Require(NPCFix::SettingsIO::Load(ini, loaded), "Saved INI could not reload");
    const auto serialize = [](const NPCFix::Configuration& value) {
        std::map<std::string,std::string> entries;
        value.WriteTo([&](std::string_view section,std::string_view key,std::string_view text) { entries[std::string(section)+"/"+std::string(key)] = text; });
        return entries;
    };
    Require(serialize(options).size()==17 && serialize(options)==serialize(loaded), "Settings/INI round-trip lost keys, toggles or fractional precision");
    { std::ifstream file(ini); const std::string text((std::istreambuf_iterator<char>(file)),{});
      Require(text.find("retained comment")!=text.npos && text.find("Keep=example")!=text.npos, "Saving erased unrelated INI contents"); }
    options.ignoreFollowers = false; options.scanInterval = 99;
    Require(NPCFix::SettingsIO::Save(ini, options) && NPCFix::SettingsIO::Load(ini, loaded) && serialize(options)==serialize(loaded), "Reload returned a stale INI cache after replacement");
    SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_READONLY);
    options.scanInterval = 100;
    Require(!NPCFix::SettingsIO::Save(ini, options) && NPCFix::SettingsIO::Load(ini, loaded) && loaded.scanInterval==99, "Failed INI save modified the existing configuration");
    SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_NORMAL);
    std::filesystem::remove(ini);
    Require(!NPCFix::SettingsIO::Load(ini, loaded), "Missing INI reported a successful reload");
    Require(NPCFix::SettingsIO::Save(ini, options), "First-time INI creation failed");
    std::filesystem::remove(ini); std::filesystem::remove(directory);

    Session session;
    Require(!session.Capture(), "Main-menu session unexpectedly active");
    session.SetActive(true);
    const auto originalEpoch = session.Capture();
    Require(originalEpoch && session.Current(*originalEpoch), "Active session token invalid");
    Require(session.RequestScan(*originalEpoch) && session.Current(*originalEpoch),
        "Queuing a scan changed the token for existing event callbacks");
    std::barrier rendezvous(2);
    bool staleAccepted = true;
    bool staleRequested = true;
    bool staleConsumed = true;
    std::jthread callback([&] {
        const auto captured = session.Capture();
        rendezvous.arrive_and_wait();
        rendezvous.arrive_and_wait();
        staleAccepted = captured && session.Current(*captured);
        staleRequested = captured && session.RequestScan(*captured);
        staleConsumed = captured && session.ConsumeScan(*captured);
    });
    rendezvous.arrive_and_wait();
    session.SetActive(false);
    const bool stopped = !session.Capture() && !session.Current(*originalEpoch);
    session.SetActive(true);
    const auto newEpoch = session.Capture();
    const bool oldRequestCleared = newEpoch && !session.ConsumeScan(*newEpoch);
    const bool newRequestAccepted = newEpoch && session.RequestScan(*newEpoch);
    rendezvous.arrive_and_wait();
    callback.join();
    Require(stopped, "Pre-load did not invalidate old session");
    Require(!staleAccepted && session.Capture(), "Queued callback crossed the save-load boundary");
    Require(oldRequestCleared && newRequestAccepted, "Pending scan was not isolated to its save session");
    Require(!staleRequested && !staleConsumed && session.ConsumeScan(*newEpoch),
        "Stale callback replaced or consumed the new session's scan");
    Require(!session.ConsumeScan(*newEpoch), "One manual request ran more than once");
    Require(session.RequestScan(*newEpoch) && session.RequestScan(*newEpoch) &&
        session.ConsumeScan(*newEpoch) && !session.ConsumeScan(*newEpoch), "Pending clicks did not coalesce");
    const auto renewed = session.Capture();
    const bool queuedBeforeReset = session.RequestScan(*renewed);
    session.Renew();
    Require(!session.Current(*renewed) && session.Capture(), "Queue reset lost activation or retained old token");
    Require(queuedBeforeReset && !session.ConsumeScan(*session.Capture()), "Queue reset retained the old scan");

    Requests<int> requests;
    for (int event = 0; event < 1000; ++event) requests.Add(1, 101, event == 999);
    Require(requests.Size() == 1, "Container event flood was not coalesced");
    requests.Add(2, 202, false);
    requests.Add(3, 303, false);
    Require(requests.Take(0).empty() && requests.Size() == 3, "Zero inspection budget lost requests");
    const auto firstChecks = requests.Take(2);
    Require(firstChecks.size() == 2 && firstChecks[0].handle == 101 && firstChecks[0].forced && firstChecks[1].handle == 202,
        "Inspection budget, FIFO or manual-force upgrade lost");
    for (int event = 0; event < 1000; ++event) requests.Add(4, 404, false);
    const auto olderRequest = requests.Take(1);
    Require(olderRequest.size() == 1 && olderRequest[0].handle == 303, "New events starved an older pending actor");
    requests.Reset();
    Require(requests.Size() == 0 && requests.Take(8).empty(), "Inspection requests survived session reset");
    requests.Add(7, 707, false);
    requests.Add(8, 808, true);
    const auto beforeYield = requests.TakeNext();
    Require(beforeYield && beforeYield->handle == 707 && requests.Size() == 1,
        "A frame budget yield discarded the next inspection");
    const auto afterYield = requests.TakeNext();
    Require(afterYield && afterYield->handle == 808 && afterYield->forced && !requests.TakeNext(),
        "The next frame lost the queued inspection");
    requests.Add(42, 101, true);
    requests.Add(43, 303, false);
    Require(!requests.Add(42, 202, false) && requests.Size() == 2, "Replacement handle duplicated its inspection request");
    const auto reloaded = requests.Take(2);
    Require(reloaded.size() == 2 && reloaded[0].handle == 202 && reloaded[0].forced && reloaded[1].handle == 303,
        "Reloaded actor retained stale handle, lost manual priority or moved behind newer requests");

    Queue<int> queue;
    Require(queue.Add(1, 101, 0, false, 60), "Initial queue insertion failed");
    Require(!queue.Add(1, 101, 0.4, true, 60) && queue.Size() == 1, "Duplicate repair queued");
    Require(queue.Take(0.49, 2).empty(), "Safety delay lost");
    Require(queue.Take(0.5, 0).empty() && queue.Size() == 1, "Zero frame budget consumed entries");
    const auto batch = queue.Take(0.5, 1);
    Require(batch.size() == 1 && batch[0].forced && batch[0].handle == 101, "Forced request lost or delay extended");
    Require(queue.CanAdd(1, 0.5, false, 60), "A cancelled repair started a cooldown");
    {
        Queue<int> budgetQueue;
        budgetQueue.Add(5, 505, 0, false, 60);
        budgetQueue.Add(6, 606, 0, false, 60);
        const auto firstFrame = budgetQueue.TakeNext(0.5);
        Require(firstFrame && firstFrame->handle == 505 && budgetQueue.Size() == 1,
            "A frame budget yield discarded the next repair");
        const auto nextFrame = budgetQueue.TakeNext(0.6);
        Require(nextFrame && nextFrame->handle == 606 && !budgetQueue.TakeNext(0.6),
            "The next frame lost the queued repair");
    }
    Require(queue.Add(1, 101, 1, false, 60) && queue.Take(2, 1).size() == 1,
        "An NPC protected during the first attempt could not be scheduled again");
    queue.RecordAttempt(1, 2);
    Require(!queue.CanAdd(1, 61.99, false, 60) && queue.CanAdd(1, 62, false, 60),
        "Cooldown did not start at engine dispatch");
    Require(queue.CanAdd(1, 2, true, 60) && !queue.Add(1, 101, 2, false, 60),
        "Manual cooldown bypass or automatic cooldown enforcement failed");
    queue.Add(2, 202, 0, false, 60);
    queue.Add(3, 303, 0, false, 60);
    Require(queue.Take(1, 1).size() == 1 && queue.Size() == 1, "Frame budget exceeded");
    queue.Prune(1000, 60);
    Require(queue.Size() == 1, "Pruning dropped a pending repair");
    queue.Reset();
    Require(queue.Size() == 0 && queue.CanAdd(1, 0, false, 60), "Load reset retained cooldown/queue");
    queue.Add(1, 101, 0, false, 0);
    queue.Add(2, 202, 0.1, false, 0);
    queue.Add(3, 303, 0.2, false, 0);
    const auto oldestRepair = queue.Take(1, 1);
    Require(oldestRepair.size() == 1 && oldestRepair[0].handle == 101, "Repair FIFO order lost");
    queue.Add(4, 404, 1, false, 0);
    const auto secondRepair = queue.Take(1.1, 1);
    const auto thirdRepair = queue.Take(1.1, 1);
    Require(secondRepair.size() == 1 && thirdRepair.size() == 1 && secondRepair[0].handle == 202 && thirdRepair[0].handle == 303,
        "New repairs overtook older due actors");
    const auto earlyRepair = queue.Take(1.49, 1);
    const auto dueRepair = queue.Take(1.5, 1);
    Require(earlyRepair.empty() && dueRepair.size() == 1 && dueRepair[0].handle == 404, "FIFO safety delay changed");
    queue.Reset();
    constexpr std::uint32_t previousHandle = 0x10001, replacementHandle = 0x20001;
    queue.Add(previousHandle, 101, 0, false, 60);
    Require(!queue.CanAdd(previousHandle, 1, false, 60) && queue.CanAdd(replacementHandle, 1, false, 60),
        "Old reference lifetime blocked a replacement handle");
    Require(queue.Add(replacementHandle, 202, 1, false, 60), "New reference inherited another handle's pending/cooldown state");
    const auto lifetimeRepairs = queue.Take(2, 2);
    Require(lifetimeRepairs.size() == 2 && lifetimeRepairs[0].handle == 101 && lifetimeRepairs[1].handle == 202,
        "Replacement repair was lost behind a stale reference");

    {
        Requests<int> coalescedRequests;
        Require(coalescedRequests.Add(1, 101, false, false), "Initial handle request was not queued");
        Require(!coalescedRequests.Add(1, 102, false, true), "Same handle key did not coalesce");
        Require(!coalescedRequests.Add(1, 103, true, false), "Forced handle update did not coalesce");
        const auto nextReq = coalescedRequests.TakeNext();
        Require(nextReq && nextReq->handle == 103 && nextReq->forced && nextReq->containerEvent,
            "Coalesced handle request lost latest handle or flags");
    }

    Require(RefreshReason::Describe(RefreshReason::None) == "none", "Empty refresh reason description mismatched");
    Require(RefreshReason::Describe(RefreshReason::Missing3D) == "missing-3d", "missing-3d description mismatched");
    Require(RefreshReason::Describe(RefreshReason::MissingFace) == "missing-face", "missing-face description mismatched");
    Require(RefreshReason::Describe(RefreshReason::MissingBodyClone) == "missing-body-clone",
        "missing-body-clone description mismatched");
    Require(RefreshReason::Describe(RefreshReason::MissingFace | RefreshReason::MissingBodyClone) ==
        "missing-face+missing-body-clone", "Combined refresh reason description mismatched");

    Require(!ShouldRunFullInventory(InventoryDecisionInput{false, true, true, true, false}),
        "Intact clothed actor unnecessarily triggered full inventory scan");
    Require(ShouldRunFullInventory(InventoryDecisionInput{true, true, true, true, false}),
        "Diagnostic check skipped full inventory scan");
    Require(ShouldRunFullInventory(InventoryDecisionInput{false, false, true, true, false}),
        "Missing biped skipped full inventory scan");
    Require(ShouldRunFullInventory(InventoryDecisionInput{false, true, false, true, false}),
        "Potentially naked actor without usable armor skipped full inventory scan");
    Require(ShouldRunFullInventory(InventoryDecisionInput{false, true, true, false, false}),
        "Unclear missing-body-clone state skipped full inventory scan");
    Require(ShouldRunFullInventory(InventoryDecisionInput{false, true, true, true, true}),
        "Missing-face check skipped full inventory scan");

    Require(ComputeRetryDelay(0, 5.0) == 5.0, "Zero-failure delay should match cooldown");
    Require(ComputeRetryDelay(1, 5.0) == kFastEscalationDelay, "First retry should use fast escalation delay");
    Require(ComputeRetryDelay(1, 60.0) == kFastEscalationDelay, "First retry should stay fast regardless of high cooldown");
    Require(ComputeRetryDelay(2, 5.0) == 25.0, "Second retry delay mismatch");
    Require(ComputeRetryDelay(3, 5.0) == 50.0, "Third retry delay mismatch");
    Require(ComputeRetryDelay(6, 5.0) == 400.0, "Sixth retry delay mismatch");
    Require(ComputeRetryDelay(7, 5.0) == kMaxRetryDelay && ComputeRetryDelay(100, 5.0) == kMaxRetryDelay,
        "Repeated retry delay exceeded upper bound");

    {
        struct HandleStub {
            std::uint32_t id{};
            explicit operator bool() const { return id != 0; }
            std::uint32_t native_handle() const { return id; }
        };

        RepairTracker<HandleStub> tracker;
        const ActorStateSnapshot brokenClone{false, true, false, true, false, false, 0x1234, RefreshReason::MissingBodyClone};
        const ActorStateSnapshot fixedClone{false, true, false, true, true, false, 0x1234, RefreshReason::None};

        tracker.BeginRefresh(1, HandleStub{1}, RefreshReason::MissingBodyClone, brokenClone, 10.0, 1.5, 0.42);
        Require(tracker.IsInFlight(1), "Started refresh was not tracked as in-flight");
        Require(tracker.CoalesceInFlight(1, HandleStub{1}, false), "In-flight refresh was not coalesced");
        Require(tracker.CoalesceInFlight(1, HandleStub{1}, true), "Forced in-flight refresh was not coalesced");
        Require(!tracker.TakeNextDue(11.4), "Post-refresh check ran before verification delay");

        tracker.BeginRefresh(2, HandleStub{2}, RefreshReason::MissingFace,
            ActorStateSnapshot{false, true, true, true, true, false, 0x2222, RefreshReason::MissingFace},
            10.2, 1.5, 0.31);
        const auto firstDue = tracker.TakeNextDue(11.5);
        Require(firstDue && firstDue->first == 1 && firstDue->second.coalescedCount == 2 && firstDue->second.forceFollowUp,
            "Coalesced verification entry lost count or follow-up flag");
        tracker.DeferVerification(1, firstDue->second, 11.5, 1.0);
        Require(tracker.IsInFlight(1) && tracker.TrackedFailureCount() == 0,
            "Unsafe verification deferral counted as a failure or dropped pending verify");

        const auto secondDue = tracker.TakeNextDue(11.8);
        Require(secondDue && secondDue->first == 2,
            "Deferred verification blocked a subsequent ready actor");
        const auto secondResolved = tracker.CompleteVerification(2, secondDue->second, fixedClone, 11.8, 5.0);
        Require(secondResolved.outcome == RepairTracker<HandleStub>::VerificationOutcome::Resolved &&
            secondResolved.observedState.Describe() == "ok" && secondResolved.repairDurationMs > 0.3,
            "Successful model repair was not marked resolved");

        const auto deferredNowDue = tracker.TakeNextDue(12.5);
        Require(deferredNowDue && deferredNowDue->first == 1, "Deferred verification did not become due");
        const auto fail1 = tracker.CompleteVerification(1, deferredNowDue->second, brokenClone, 12.5, 5.0);
        Require(fail1.outcome == RepairTracker<HandleStub>::VerificationOutcome::Unresolved &&
            fail1.failures == 1 && fail1.retryDelay == kFastEscalationDelay && tracker.IsInBackoff(1, 18.0),
            "First unresolved repair did not start retry backoff");

        Require(!tracker.EvaluateStateChangeDuringBackoff(1, brokenClone),
            "Identical state incorrectly cleared retry backoff");

        const ActorStateSnapshot changedArmor{false, true, false, true, false, false, 0x9999, RefreshReason::MissingBodyClone};
        Require(tracker.EvaluateStateChangeDuringBackoff(1, changedArmor) && !tracker.IsInBackoff(1, 20.0),
            "Genuine armor state change did not reset retry backoff for immediate inspection");

        tracker.BeginRefresh(1, HandleStub{1}, RefreshReason::MissingBodyClone, brokenClone, 30.0, 1.5, 0.25);
        auto dueAgain = tracker.TakeNextDue(31.5);
        Require(dueAgain.has_value(), "Expected verification due");
        const auto failAgain1 = tracker.CompleteVerification(1, dueAgain->second, brokenClone, 31.5, 5.0);
        tracker.BeginRefresh(1, HandleStub{1}, RefreshReason::MissingBodyClone, brokenClone, 50.0, 1.5, 0.25);
        dueAgain = tracker.TakeNextDue(51.5);
        Require(dueAgain.has_value(), "Expected second verification due");
        const auto failAgain2 = tracker.CompleteVerification(1, dueAgain->second, brokenClone, 51.5, 5.0);
        Require(failAgain1.failures == 1 && failAgain2.failures == 2 && failAgain2.retryDelay == 25.0,
            "Repeated failures did not escalate retry delay");

        const ActorStateSnapshot remainingFace{false, true, true, true, true, false, 0x1234, RefreshReason::MissingFace};
        tracker.BeginRefresh(1, HandleStub{1}, RefreshReason::MissingBodyClone, brokenClone, 85.0, 1.5, 0.20);
        dueAgain = tracker.TakeNextDue(86.5);
        Require(dueAgain.has_value(), "Expected partial-resolution verification due");
        const auto partialResolved = tracker.CompleteVerification(1, dueAgain->second, remainingFace, 86.5, 5.0);
        Require(partialResolved.outcome == RepairTracker<HandleStub>::VerificationOutcome::Resolved &&
            partialResolved.followUpRequested && tracker.TrackedFailureCount() == 0,
            "Resolved target reason with new symptom failed to reset streak or schedule follow-up");

        const ActorStateSnapshot lost3D{false, false, false, false, false, false, 0, RefreshReason::Missing3D};
        tracker.BeginRefresh(3, HandleStub{3}, RefreshReason::MissingBodyClone, brokenClone, 90.0, 1.5, 0.15);
        const auto lostDue = tracker.TakeNextDue(91.5);
        Require(lostDue.has_value(), "Expected verification due for lost-3D check");
        const auto lostOutcome = tracker.CompleteVerification(3, lostDue->second, lost3D, 91.5, 5.0);
        Require(lostOutcome.outcome == RepairTracker<HandleStub>::VerificationOutcome::Unresolved &&
            lostOutcome.observedState.Describe() == "missing-3d",
            "Missing 3D during verification was treated as resolved");
    }

    {
        struct HandleStub {
            std::uint32_t id{};
            explicit operator bool() const { return id != 0; }
            std::uint32_t native_handle() const { return id; }
        };

        IncrementalDiscovery<HandleStub> discovery;
        std::vector<std::uint32_t> emitted;
        const std::vector<HandleStub> highHandles{HandleStub{101}, HandleStub{102}, HandleStub{0}, HandleStub{103}, HandleStub{104}};

        discovery.Start(false);
        Require(discovery.CurrentStage() == IncrementalDiscovery<HandleStub>::Stage::HighProcess,
            "Discovery did not start in HighProcess stage");
        discovery.StepHighProcess(highHandles, 2, [&](std::uint32_t id, HandleStub, bool forced) {
            Require(!forced, "Unexpected forced flag in passive sweep");
            emitted.push_back(id);
        });
        Require(emitted.size() == 2 && discovery.CurrentStage() == IncrementalDiscovery<HandleStub>::Stage::HighProcess,
            "HighProcess batch exceeded packet budget");

        discovery.StepHighProcess(highHandles, 2, [&](std::uint32_t id, HandleStub, bool) { emitted.push_back(id); });
        Require(emitted.size() == 3 && discovery.CurrentStage() == IncrementalDiscovery<HandleStub>::Stage::HighProcess,
            "HighProcess packet did not advance cleanly over invalid handle");

        discovery.StepHighProcess(highHandles, 2, [&](std::uint32_t id, HandleStub, bool) { emitted.push_back(id); });
        Require(emitted.size() == 4 && discovery.CurrentStage() == IncrementalDiscovery<HandleStub>::Stage::CollectCell,
            "HighProcess did not transition to CollectCell");

        discovery.BeginCellCollection();
        discovery.AcceptCellHandle(103, HandleStub{103});
        discovery.AcceptCellHandle(201, HandleStub{201});
        discovery.AcceptCellHandle(202, HandleStub{202});
        discovery.AcceptCellHandle(203, HandleStub{203});
        discovery.FinishCellCollection(true);
        Require(discovery.CurrentStage() == IncrementalDiscovery<HandleStub>::Stage::DrainCell,
            "Cell collection did not transition to DrainCell");

        discovery.StepCellActors(2, [&](std::uint32_t id, HandleStub, bool) { emitted.push_back(id); });
        Require(emitted.size() == 6 && discovery.IsActive(), "DrainCell batch drained too many actors");

        discovery.Start(false);
        Require(discovery.CurrentStage() == IncrementalDiscovery<HandleStub>::Stage::DrainCell && !discovery.IsForced(),
            "Passive Start interrupted an active discovery sweep");

        discovery.StepCellActors(2, [&](std::uint32_t id, HandleStub, bool) { emitted.push_back(id); });
        Require(emitted.size() == 7 && !discovery.IsActive() &&
            discovery.CurrentStage() == IncrementalDiscovery<HandleStub>::Stage::Idle,
            "Incremental discovery did not finish to Idle");

        discovery.Start(false);
        discovery.Start(true);
        Require(discovery.IsForced() && discovery.CurrentStage() == IncrementalDiscovery<HandleStub>::Stage::HighProcess,
            "Manual Start did not escalate passive sweep to forced restart");
    }

    // v1.3.6 regression checks: new refresh reasons, multi-runtime alpha/subtree/ancestor/cull helpers,
    // clothing-mask verification, clothing->visual immediate follow-up, and bounded deferral cap.
    {
        Require(RefreshReason::Describe(RefreshReason::MissingBiped | RefreshReason::ZeroAlpha | RefreshReason::BipedDesync)
            == "missing-biped+biped-desync+zero-alpha", "Extended refresh reason description mismatched");
        Require(ShouldRunFullInventory(InventoryDecisionInput{false, true, true, true, false, true, false}),
            "Part fault skipped full inventory scan");
        Require(ShouldRunFullInventory(InventoryDecisionInput{false, true, true, true, false, false, true}),
            "Hands/feet outfit check skipped full inventory scan");

        struct HandleStub {
            std::uint32_t id{};
            explicit operator bool() const { return id != 0; }
            std::uint32_t native_handle() const { return id; }
        };

        RepairTracker<HandleStub> tracker;
        const ActorStateSnapshot nakedBrokenModel{true, true, false, false, false, true, 0, RefreshReason::MissingBodyClone};
        const ActorStateSnapshot nakedFixedModel{true, true, false, false, true, true, 0, RefreshReason::None};
        tracker.BeginRefresh(10, HandleStub{10}, RefreshReason::MissingBodyClone, nakedBrokenModel, 1.0, 1.5, 0.2, ClothingMask::None);
        const auto d10 = tracker.TakeNextDue(3.0);
        Require(d10.has_value(), "Expected corpse verification due");
        const auto r10 = tracker.CompleteVerification(10, d10->second, nakedFixedModel, 3.0, 60.0);
        Require(r10.outcome == RepairTracker<HandleStub>::VerificationOutcome::Resolved,
            "Model-only repair on naked actor/corpse was falsely marked unresolved");

        const ActorStateSnapshot nakedStart{false, true, false, false, true, true, 0, RefreshReason::None};
        const ActorStateSnapshot dressedDesync{false, true, false, false, true, false, 0xABCD, RefreshReason::BipedDesync};
        tracker.BeginRefresh(11, HandleStub{11}, RefreshReason::None, nakedStart, 5.0, 1.5, 0.0, ClothingMask::Body);
        const auto d11 = tracker.TakeNextDue(7.0);
        Require(d11.has_value(), "Expected equip-only verification due");
        const auto r11 = tracker.CompleteVerification(11, d11->second, dressedDesync, 7.0, 60.0);
        Require(r11.outcome == RepairTracker<HandleStub>::VerificationOutcome::Resolved && r11.followUpRequested,
            "Progressed clothing repair with BipedDesync failed to trigger immediate visual follow-up");

        tracker.BeginRefresh(12, HandleStub{12}, RefreshReason::Missing3D, nakedBrokenModel, 10.0, 1.0, 0.1);
        auto d12 = tracker.TakeNextDue(11.0);
        Require(d12.has_value() && tracker.DeferVerification(12, d12->second, 11.0, 1.0, 2), "First deferral rejected");
        d12 = tracker.TakeNextDue(12.0);
        Require(d12.has_value() && tracker.DeferVerification(12, d12->second, 12.0, 1.0, 2), "Second deferral rejected");
        d12 = tracker.TakeNextDue(13.0);
        Require(d12.has_value() && !tracker.DeferVerification(12, d12->second, 13.0, 1.0, 2), "Deferral cap was exceeded");
        Require(!tracker.IsInFlight(12), "Abandoned verification stayed in-flight");

        // Test all three Node culling fallback paths (GetAppCulled, GetFlags, flags)
        struct FlagBits {
            unsigned bits{};
            bool any(unsigned f) const { return (bits & f) != 0; }
            void reset(unsigned f) { bits &= ~f; }
        };
        struct NodeAppCull {
            bool culled{true};
            bool GetAppCulled() const { return culled; }
            void SetAppCulled(bool v) { culled = v; }
        };
        struct NodeGetFlags {
            enum Flag : unsigned { kHidden = 1 };
            FlagBits fb{kHidden};
            FlagBits& GetFlags() { return fb; }
        };
        struct NodeDirectFlags {
            enum Flag : unsigned { kHidden = 1 };
            FlagBits flags{kHidden};
        };
        NodeAppCull n1; NodeGetFlags n2; NodeDirectFlags n3;
        Require(NPCFix::ActorAccess::IsNodeCulled(&n1) && NPCFix::ActorAccess::UncullNode(&n1) && !NPCFix::ActorAccess::IsNodeCulled(&n1),
            "AppCulled node helper failed");
        Require(NPCFix::ActorAccess::IsNodeCulled(&n2) && NPCFix::ActorAccess::UncullNode(&n2) && !NPCFix::ActorAccess::IsNodeCulled(&n2),
            "GetFlags node helper failed");
        Require(NPCFix::ActorAccess::IsNodeCulled(&n3) && NPCFix::ActorAccess::UncullNode(&n3) && !NPCFix::ActorAccess::IsNodeCulled(&n3),
            "Direct flags node helper failed");

        // Multi-runtime BSFadeNode::GetFadeRuntimeData() + HighProcessData::fadeAlpha + ancestor zero-scale helpers.
        struct MockFadeRuntime { float currentFade{1.0f}; };
        struct MockFadeNode {
            MockFadeRuntime rt;
            MockFadeRuntime& GetFadeRuntimeData() { return rt; }
            MockFadeNode* AsFadeNode() { return this; }
        };
        struct MockHigh { float fadeAlpha{1.0f}; };
        struct MockProc { MockHigh* high{}; };
        struct MockRuntimeData { MockProc* currentProcess{}; };
        struct MockAlphaActor {
            MockFadeNode fade;
            MockHigh high;
            MockProc proc{&high};
            MockRuntimeData rd{&proc};
            MockFadeNode* Get3D() { return &fade; }
            MockRuntimeData& GetActorRuntimeData() { return rd; }
        };
        MockAlphaActor alphaActor;
        alphaActor.fade.rt.currentFade = 0.0f;
        alphaActor.high.fadeAlpha = 0.02f;
        Require(NPCFix::ActorAccess::GetActorAlpha(&alphaActor) <= 0.01f, "Multi-runtime fade runtime data was not read");
        Require(NPCFix::ActorAccess::ResetActorAlpha(&alphaActor), "ResetActorAlpha did not update runtime fade fields");
        Require(alphaActor.fade.rt.currentFade == 1.0f && alphaActor.high.fadeAlpha == 1.0f,
            "ResetActorAlpha failed to restore both BSFadeNode and HighProcessData fade values");

        struct MockBaseNode {
            MockBaseNode* parent{};
            struct { float scale{1.0f}; } local;
        };
        struct MockDerivedNode : MockBaseNode {};
        MockBaseNode rootNode;
        MockDerivedNode pelvisNode, partNode;
        pelvisNode.parent = &rootNode;
        pelvisNode.local.scale = 0.0f;
        partNode.parent = &pelvisNode;
        Require(NPCFix::ActorAccess::HasCollapsedAncestorBone(&partNode, &rootNode, 0.001f),
            "Collapsed intermediate skeleton bone was missed");
        Require(NPCFix::ActorAccess::RepairCollapsedAncestorBones(&partNode, &rootNode, 0.001f),
            "Collapsed intermediate skeleton bone was not repaired");
        Require(pelvisNode.local.scale == 1.0f && !NPCFix::ActorAccess::HasCollapsedAncestorBone(&partNode, &rootNode, 0.001f),
            "Repaired ancestor bone did not restore scale to 1.0");
    }


    // v1.3.8 regression checks: ash-pile ExtraDataType guard, ExtraCount stack helper, zero-alloc container iteration.
    {
        struct MockExtraList {
            int activeType{42};
            std::int32_t stackCount{3};
            bool HasType(int t) const { return t == activeType; }
            std::int32_t GetCount() const { return stackCount; }
        };
        struct MockContainerObj {
            int* obj{};
            std::int32_t count{};
        };
        struct MockContainer {
            MockContainerObj** containerObjects{};
            std::uint32_t numContainerObjects{};
        };
        struct MockActor {
            MockExtraList extraList;
            MockContainer* container{};
            MockContainer* GetContainer() { return container; }
        };
        int formA = 1, formB = 2;
        MockContainerObj o1{&formA, 2}, o2{&formB, 0};
        MockContainerObj* arr[2]{&o1, &o2};
        MockContainer cont{arr, 2};
        MockActor mockActor;
        mockActor.container = &cont;

        Require(NPCFix::ActorAccess::HasExtraDataType(&mockActor, 42), "Ash-pile ExtraDataType check missed active type");
        Require(!NPCFix::ActorAccess::HasExtraDataType(&mockActor, 99), "Ash-pile ExtraDataType check matched absent type");
        Require(NPCFix::ActorAccess::GetExtraListCount(&mockActor.extraList) == 3, "Stacked ExtraCount was ignored");
        mockActor.extraList.stackCount = 0;
        Require(NPCFix::ActorAccess::GetExtraListCount(&mockActor.extraList) == 1, "Zero/invalid ExtraCount did not clamp to 1");

        int seenObj = 0, seenCount = 0;
        const bool iterated = NPCFix::ActorAccess::ForEachBaseContainerObject(&mockActor, [&](int* obj, std::int32_t count) {
            seenObj += *obj;
            seenCount += count;
        });
        Require(iterated && seenObj == 1 && seenCount == 2, "Zero-alloc base container iteration returned wrong items/counts");
    }


    // v1.3.9 regression checks: sleep-transition helper, culled ancestor unhide, UpdateNodeTransform, HasSeen.
    {
        struct SleepState { int s{}; int GetSitSleepState() const { return s; } };
        struct SleepActor { SleepState st; SleepState* AsActorState() { return &st; } };
        SleepActor sa;
        sa.st.s = 0;
        Require(!NPCFix::ActorAccess::IsSleepingOrBedTransition(&sa, 5, 8), "Standing actor treated as sleeping");
        for (int state : {1, 2, 3, 4}) {
            sa.st.s = state;
            Require(!NPCFix::ActorAccess::IsSleepingOrBedTransition(&sa, 5, 8), "Sitting state was treated as sleeping");
        }
        for (int state : {5, 6, 7, 8}) {
            sa.st.s = state;
            Require(NPCFix::ActorAccess::IsSleepingOrBedTransition(&sa, 5, 8), "Bed transition or sleep state was missed");
        }

        struct MockUpdateData { int flags{}; };
        struct AncestorNode {
            AncestorNode* parent{};
            bool culled{};
            int updates{};
            bool GetAppCulled() const { return culled; }
            void SetAppCulled(bool v) { culled = v; }
            void Update(MockUpdateData&) { ++updates; }
        };
        AncestorNode rootN, midN, leafN;
        midN.parent = &rootN;
        midN.culled = true;
        leafN.parent = &midN;
        Require(NPCFix::ActorAccess::HasCulledAncestorNode(&leafN, &rootN), "Hidden intermediate ancestor bone was missed");
        Require(NPCFix::ActorAccess::UncullAncestorNodes(&leafN, &rootN) && !midN.culled, "Hidden intermediate ancestor bone was not unculled");
        NPCFix::ActorAccess::UpdateNodeTransform<AncestorNode, MockUpdateData>(&rootN);
        Require(rootN.updates == 1, "UpdateNodeTransform did not refresh world transforms");

        struct HandleStub {
            std::uint32_t id{};
            explicit operator bool() const { return id != 0; }
            std::uint32_t native_handle() const { return id; }
        };
        IncrementalDiscovery<HandleStub> disc;
        disc.Start(false);
        const std::vector<HandleStub> hs{HandleStub{42}};
        disc.StepHighProcess(hs, 4, [](std::uint32_t, HandleStub, bool) {});
        Require(disc.HasSeen(42) && !disc.HasSeen(99), "IncrementalDiscovery::HasSeen returned wrong membership");
    }


    // v1.4.0 regression checks: RemoveExtraDataType safely clears stuck kCannotWear.
    {
        struct MockRemovableExtra {
            int active{0x3E};
            bool HasType(int t) const { return t == active; }
            void RemoveByType(int t) { if (t == active) active = 0; }
        };
        MockRemovableExtra x;
        Require(NPCFix::ActorAccess::RemoveExtraDataType(&x, 0x3E) && x.active == 0, "RemoveExtraDataType failed to clear kCannotWear");
        Require(!NPCFix::ActorAccess::RemoveExtraDataType(&x, 0x3E), "RemoveExtraDataType reported removal when absent");

        struct MockEnumSet { std::uint32_t raw{0x4u}; std::uint32_t underlying() const { return raw; } };
        struct MockArmor { MockEnumSet GetSlotMask() const { return {}; } };
        MockArmor ma;
        Require(NPCFix::ActorAccess::GetSlotMaskValue(&ma) == 0x4u, "GetSlotMaskValue failed on REX::EnumSet::underlying()");
    }

    std::cout << checks << " policy regression checks passed\n";
    return 0;
}
int main() { try { return Run(); } catch (const std::exception& error) { std::cerr << "FAILED: " << error.what() << '\n'; return 1; } }
