#include "one_up.h"

#include <windows.h>

#include <cstdint>
#include <cstdlib>
#include <string>

#include "MinHook.h"
#include "../ipc.h"
#include "../state.h"

namespace {

constexpr uintptr_t kGamePlayUpdateOffset = 0x34D70;  // GamePlayState::Update (vt[0x0C])
constexpr int kLivesOffset         = 0x10;  // LevelProgress::lives
constexpr int kLivesSnapshotOffset = 0x34;  // LevelProgress::lives_snapshot

SRWLOCK g_lock = SRWLOCK_INIT;
int g_received = 0;
int g_applied  = 0;

}  // namespace

// File scope, unqualified: the naked detour's inline asm references these by name, and
// MSVC's inline assembler doesn't reliably parse qualified names.
static void* g_one_up_original = nullptr;

static void __cdecl OneUpTick() {
    const auto obj = static_cast<uintptr_t>(state::g_level_obj);
    if (!obj) {
        return;
    }
    int owed;
    int applied;
    AcquireSRWLockExclusive(&g_lock);
    owed = g_received - g_applied;
    if (owed > 0) {
        g_applied = g_received;
    }
    applied = g_applied;
    ReleaseSRWLockExclusive(&g_lock);
    if (owed <= 0) {
        return;
    }
    auto* lives    = reinterpret_cast<volatile int32_t*>(obj + kLivesOffset);
    auto* snapshot = reinterpret_cast<volatile int32_t*>(obj + kLivesSnapshotOffset);
    *lives += owed;
    // The snapshot is what a level restart (and the boundary clamp) restores lives from;
    // bump it too so the granted lives survive that.
    *snapshot += owed;
    ipc::Log("1-Up x" + std::to_string(owed) + " applied, lives: " + std::to_string(*lives));
    ipc::QueueSend("ONE_UPS_APPLIED " + std::to_string(applied));
}

// Pass-through detour: preserve every register and flag, run the tick, then tail-jump to
// the original with the caller's stack untouched (arg count doesn't matter this way).
__declspec(naked) static void Detour_GamePlayUpdate() {
    __asm {
        pushad
        pushfd
        call OneUpTick
        popfd
        popad
        jmp dword ptr [g_one_up_original]
    }
}

namespace hooks {
namespace {

void HandleLine(const std::string& line) {
    if (line.rfind("ONE_UPS ", 0) != 0) {
        return;
    }
    char* end = nullptr;
    const long received = strtol(line.c_str() + 8, &end, 10);
    const long applied  = strtol(end, nullptr, 10);
    AcquireSRWLockExclusive(&g_lock);
    g_received = static_cast<int>(received);
    if (applied > g_applied) {
        g_applied = static_cast<int>(applied);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

}  // namespace

bool InstallOneUp() {
    ipc::RegisterHandler(HandleLine);
    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    void* target = reinterpret_cast<void*>(base + kGamePlayUpdateOffset);
    if (MH_CreateHook(target, reinterpret_cast<void*>(&Detour_GamePlayUpdate),
                      &g_one_up_original) != MH_OK) {
        return false;
    }
    return MH_EnableHook(target) == MH_OK;
}

}  // namespace hooks
