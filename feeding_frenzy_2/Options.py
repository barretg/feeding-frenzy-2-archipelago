from dataclasses import dataclass
from Options import Choice, Toggle, Range, PerGameCommonOptions


class DeathLink(Toggle):
    """When you lose a life, everyone dies. When you receive a death, you lose a life."""
    display_name = "Death Link"

class DeathLinkAmnesty(Range):
    """Set number of deaths to ignore before sending out a deathlink."""
    display_name = "Death Link Amnesty"
    range_start = 0
    range_end = 10
    default = 2

class LevelShuffle(Toggle):
    """Randomize which level content appears at each map slot.
    Bonus levels (which have only a completion check) may appear at any position."""
    display_name = "Level Shuffle"


class Powerupsanity(Toggle):
    """Power-ups (Speed Boost, Frenzy, Fury, Stun, Shield, Lure, Light, Time, Shrink Shroom,
    Starfish, 1-Up) cannot be picked up until their item is received. Locked power-ups are
    passed through untouched."""
    display_name = "Power-up-sanity"


class Frenzsanity(Toggle):
    """Adds 5 Progressive Frenzy items. With none, the Frenzy multiplier never builds; each one
    raises the cap by one tier, up to Mega Frenzy."""
    display_name = "Frenzsanity"


class PlayerFishRandomizer(Toggle):
    """Each level has you play as a random one of the playable fish. The choice is fixed per
    seed, so replaying a level gives you the same fish."""
    display_name = "Player Fish Randomizer"


class EnemyFishRandomizer(Choice):
    """Replace each kind of enemy fish in a level with another. The choice is fixed per seed.
    What you can eat at each growth stage does not change, only which fish fills each role.
    Bosses, poison fish, golden fish, glow fish, jellyfish, bugs and pelicans are not affected.

    Off: Vanilla fish.
    Type: Each kind of fish becomes another kind from the same size tier.
    Type And Size: Each kind of fish becomes any other kind, scaled to the size of the fish it
    replaces. Expect tiny sharks and giant pufferfish."""
    display_name = "Enemy Fish Randomizer"
    option_off = 0
    option_type = 1
    option_type_and_size = 2
    alias_false = 0  # unquoted "off" in a yaml is a boolean
    default = 0


@dataclass
class FF2Options(PerGameCommonOptions):
    death_link:         DeathLink
    death_link_amnesty: DeathLinkAmnesty
    level_shuffle:      LevelShuffle
    powerupsanity:      Powerupsanity
    frenzsanity:        Frenzsanity
    player_fish_randomizer: PlayerFishRandomizer
    enemy_fish_randomizer:  EnemyFishRandomizer
