#include "powerup_gate.h"

#include <windows.h>

#include <cstdint>
#include <cstdlib>
#include <string>

#include "MinHook.h"
#include "../ipc.h"
#include "../state.h"

namespace hooks {
namespace {

// Eater::OnCollide(Actor* victim). Runs victim->vt[0xA8]/[0x78]/[0xC0] checks, then
// eater->vt[0x10] (Eat, 0x47A250) which queues the victim into player+0xFC; the queue
// is drained at 0x42A98C, which calls victim->vt[0x90] (OnEaten, the power-up effect).
// Confirmed live that fish, stars and power-ups all pass through here.
constexpr uintptr_t kOnCollideOffset = 0x3DEE0;

// Eater::PlayerFish_Eat(Actor* victim, float), PlayerFish's Eater vt[0x10]. The only
// player-side route into the eat queue (Fish_Eat -> Eater::Eat -> victim->vt[0xCC] +
// queue push); it is reached only through the vtable. Suck calls it without going
// through OnCollide, so gating OnCollide alone let sucked power-ups through.
constexpr uintptr_t kPlayerEatOffset = 0x7A250;

// Actor vtables (RTTI-confirmed, image base 0x400000) and the POWERUPS_UNLOCKED bit that
// gates each. Bit order must match Client.py's POWERUP_ITEMS.
struct GatedClass {
    uintptr_t vtable_offset;
    int bit;
};
constexpr GatedClass kGatedClasses[] = {
    {0x154FE4, 0},  // BonusSpeed
    {0x154544, 1},  // Bonus2X
    {0x154674, 2},  // BonusFury
    {0x155244, 3},  // BonusStun
    {0x154D5C, 4},  // BonusShield
    {0x154C24, 5},  // BonusLure
    {0x154AFC, 6},  // BonusLight
    {0x155384, 7},  // BonusTime
    {0x154E8C, 8},  // BonusShrinkShroom
    {0x155114, 9},  // BonusStar
    {0x15560C, 9},  // MermaidStar (dropped by the mermaid)
    {0x1543F4, 10}, // Bonus1Up
};
constexpr int kShrinkShroomBit = 8;
constexpr int kPowerupCount = 11;
constexpr uint32_t kAllUnlocked = (1u << kPowerupCount) - 1;

using OnCollideFn = void(__thiscall*)(void* self, void* victim);
using EatFn       = void(__thiscall*)(void* self, void* victim, float arg);
OnCollideFn g_original = nullptr;
EatFn g_original_eat   = nullptr;
uintptr_t g_base = 0;
volatile uint32_t g_unlocked = kAllUnlocked;
// Seeds generated before boss levels required the Shrink Shroom: let it through on boss
// levels so those seeds stay beatable (suck used to bypass the gate there by accident).
volatile bool g_shroom_boss_free = false;

uint32_t EffectiveUnlocked() {
    uint32_t mask = g_unlocked;
    if (g_shroom_boss_free) {
        const int slot = state::CurrentSlot();
        if (slot >= 0 && state::IsBossContentLevel(state::ContentLevel(slot))) {
            mask |= 1u << kShrinkShroomBit;
        }
    }
    return mask;
}

bool IsLocked(void* victim) {
    if (!victim) {
        return false;
    }
    uintptr_t vt = *reinterpret_cast<uintptr_t*>(victim) - g_base;
    for (const GatedClass& c : kGatedClasses) {
        if (vt == c.vtable_offset) {
            return (EffectiveUnlocked() & (1u << c.bit)) == 0;
        }
    }
    return false;
}

// __fastcall stands in for __thiscall on a detour: ecx = self, edx = unused, stack arg
// = victim, callee cleans 4 bytes, matching the original's `ret 4`.
void __fastcall Detour_OnCollide(void* self, void* /*edx*/, void* victim) {
    if (IsLocked(victim)) {
        return;
    }
    g_original(self, victim);
}

// Same convention, two stack args (victim, float), `ret 8`.
void __fastcall Detour_PlayerEat(void* self, void* /*edx*/, void* victim, float arg) {
    if (IsLocked(victim)) {
        return;
    }
    g_original_eat(self, victim, arg);
}

void HandleLine(const std::string& line) {
    if (line.rfind("POWERUPS_UNLOCKED ", 0) == 0) {
        g_unlocked = static_cast<uint32_t>(strtoul(line.c_str() + 18, nullptr, 10)) & kAllUnlocked;
        ipc::Log("Power-ups unlocked mask = " + std::to_string(g_unlocked));
    } else if (line.rfind("SHROOM_BOSS_FREE ", 0) == 0) {
        g_shroom_boss_free = line.size() > 17 && line[17] != '0';
    }
}

}  // namespace

bool InstallPowerupGate() {
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    ipc::RegisterHandler(HandleLine);

    void* target = reinterpret_cast<void*>(g_base + kOnCollideOffset);
    if (MH_CreateHook(target, reinterpret_cast<void*>(&Detour_OnCollide),
                      reinterpret_cast<void**>(&g_original)) != MH_OK ||
        MH_EnableHook(target) != MH_OK) {
        return false;
    }
    void* eat = reinterpret_cast<void*>(g_base + kPlayerEatOffset);
    if (MH_CreateHook(eat, reinterpret_cast<void*>(&Detour_PlayerEat),
                      reinterpret_cast<void**>(&g_original_eat)) != MH_OK) {
        return false;
    }
    return MH_EnableHook(eat) == MH_OK;
}

}  // namespace hooks
