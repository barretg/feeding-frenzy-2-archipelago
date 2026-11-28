#pragma once

namespace hooks {

// Received 1-Ups, applied only while a level is actually being played. Detours
// FeedingFrenzyTwo::GamePlayState::Update (base+0x34D70), which the state manager runs
// every frame only during gameplay (not on menus, map, intros or stage-complete screens),
// and grants owed lives from there, on the game thread.
//
// Python drives it with absolute counters, so repeats and reorderings are harmless:
//   Python -> DLL:  "ONE_UPS <received> <applied>"  (total 1-Ups received, and how many
//                                                    are already applied per data storage)
//   DLL -> Python:  "ONE_UPS_APPLIED <applied>"      (new applied total)
// The DLL keeps max(applied) it has seen or done, and grants received - applied.
bool InstallOneUp();

}  // namespace hooks
