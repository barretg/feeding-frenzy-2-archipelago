#pragma once

namespace hooks {

// Player/enemy fish randomizer. Rewrites each stage's parsed spawn records before the game
// builds any actors from them. Everything is derived from one seed plus the stage's content
// id, so the same seed always produces the same fish and nothing else has to be stored.
//
//   Python -> DLL:  "FISH_RANDOMIZER <player 0|1> <enemy 0|1|2> <seed>\n"
//                   enemy: 0 = off, 1 = type, 2 = type_and_size (matches Options.py)
//
// Takes effect on the next stage load.
bool InstallFishRandomizer();

}  // namespace hooks
