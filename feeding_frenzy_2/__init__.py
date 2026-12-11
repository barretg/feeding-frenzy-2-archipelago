from typing import ClassVar, Dict, List
import settings
from BaseClasses import Item, ItemClassification, Region, Tutorial
from worlds.AutoWorld import WebWorld, World
from worlds.LauncherComponents import Component, components, Type, launch_subprocess

from .Items import FF2Item, ITEM_TABLE, POWERUP_ITEMS, item_name_to_id, item_descriptions
from .Locations import (FF2Location, LOCATION_TABLE, ZONE_BOUNDARIES,
                        location_name_to_id, location_descriptions,
                        fish_required_for_zone, zone_for_level_id)
from .Options import FF2Options

GAME_NAME              = "Feeding Frenzy 2"
PROGRESSIVE_FISH_COUNT = 10
EXTRA_FISH             = 2
TOTAL_FISH_ITEMS       = PROGRESSIVE_FISH_COUNT + EXTRA_FISH
DASH_COUNT             = 1
SUCK_COUNT             = 1
FRENZY_COUNT           = 5
TOTAL_LOCATIONS        = len(LOCATION_TABLE)

# 0-indexed content level that can't be cleared without Dash (level 58)
DASH_REQUIRED_LEVEL_ID = 57

# 0-indexed content levels where the Light power-up spawns (Eddie the angler levels).
# Only in logic with Power-up-sanity on.
LIGHT_REQUIRED_LEVEL_IDS = (16, 17, 18, 19, 20, 51, 52, 53)

# 0-indexed content levels that are boss fights (levels 45, 48, 51, 57, 60). The boss can
# only be beaten with the Shrink Shroom power-up. Only in logic with Power-up-sanity on.
# Mirrors state::IsBossContentLevel in native/ff2ap_hooks/state.cpp.
BOSS_LEVEL_IDS = (44, 47, 50, 56, 59)


# ── Launcher registration ─────────────────────────────────────────────────────

def _launch_client(*args: str):
    from .Client import main
    launch_subprocess(main, name="Feeding Frenzy 2 Client", args=args)


components.append(Component(
    "Feeding Frenzy 2 Client",
    func=_launch_client,
    component_type=Type.CLIENT,
    game_name=GAME_NAME,
    description="Connect to the Archipelago server for Feeding Frenzy 2.",
))


# ── Settings ──────────────────────────────────────────────────────────────────

class FF2Settings(settings.Group):
    class GameDirectory(settings.OptionalUserFolderPath):
        """
        Path to the Feeding Frenzy 2 Deluxe install directory (the folder containing
        popcapgame1.exe). Used by the client to launch the game and to place the
        dsound.dll/ff2ap_hooks.dll injection pair that enforces the fish-gated level
        boundary in-process. Picked once via the client's Launch Game button and
        remembered here afterward.
        """
        description = "Feeding Frenzy 2 install directory"

    game_directory: GameDirectory = GameDirectory("")


# ── Web world ─────────────────────────────────────────────────────────────────

class FF2WebWorld(WebWorld):
    theme = "ocean"
    item_descriptions      = item_descriptions
    location_descriptions  = location_descriptions
    tutorials = [Tutorial(
        tutorial_name="Setup Guide",
        description="A guide to setting up Feeding Frenzy 2 Archipelago.",
        language="English",
        file_name="setup_en.md",
        link="setup/en",
        authors=["archipelago"],
    )]


# ── World ─────────────────────────────────────────────────────────────────────

class FF2World(World):
    """
    Feeding Frenzy 2: Shipwreck Showdown is a casual arcade game where you
    play as a fish eating smaller fish to grow bigger. Collect Progressive Fish
    items to unlock new zones, and reach the final boss to win!
    """

    game              = GAME_NAME
    web               = FF2WebWorld()
    options_dataclass = FF2Options
    settings: ClassVar[FF2Settings]

    item_name_to_id:     Dict[str, int] = item_name_to_id
    location_name_to_id: Dict[str, int] = location_name_to_id

    def generate_early(self) -> None:
        if self.options.level_shuffle:
            indices = list(range(1, 59))
            self.random.shuffle(indices)
            self.level_shuffle: List[int] = [0] + indices + [59]
        else:
            self.level_shuffle: List[int] = list(range(60))
        # The game derives every fish swap from this one number (see
        # native/ff2ap_hooks/hooks/fish_randomizer.cpp), so it's all the server has to keep.
        self.fish_seed: int = 0
        if self.options.player_fish_randomizer or self.options.enemy_fish_randomizer:
            self.fish_seed = self.random.getrandbits(32)

    def create_item(self, name: str) -> FF2Item:
        data = ITEM_TABLE[name]
        return FF2Item(name, data.classification, data.code, self.player)

    def create_items(self) -> None:
        for _ in range(TOTAL_FISH_ITEMS):
            self.multiworld.itempool.append(self.create_item("Progressive Fish"))
        for _ in range(DASH_COUNT):
            self.multiworld.itempool.append(self.create_item("Dash"))
        for _ in range(SUCK_COUNT):
            self.multiworld.itempool.append(self.create_item("Suck"))
        extra: List[str] = []
        if self.options.frenzsanity:
            extra += ["Progressive Frenzy"] * FRENZY_COUNT
        if self.options.powerupsanity:
            extra += list(POWERUP_ITEMS)
        for name in extra:
            self.multiworld.itempool.append(self.create_item(name))
        filler = TOTAL_LOCATIONS - TOTAL_FISH_ITEMS - DASH_COUNT - SUCK_COUNT - len(extra)
        for _ in range(filler):
            self.multiworld.itempool.append(self.create_item("1-Up"))

    def create_regions(self) -> None:
        menu_region = Region("Menu", self.player, self.multiworld)
        self.multiworld.regions.append(menu_region)

        zone_regions: List[Region] = []
        for zone_idx in range(len(ZONE_BOUNDARIES)):
            zone_region = Region(f"Zone {zone_idx}", self.player, self.multiworld)
            self.multiworld.regions.append(zone_region)
            zone_regions.append(zone_region)

        goal_region = Region("Goal", self.player, self.multiworld)
        self.multiworld.regions.append(goal_region)

        # Menu -> Zone 0 (free)
        menu_region.connect(zone_regions[0])

        # Zone N -> Zone N+1 (requires N+1 fish)
        for zone_idx in range(len(ZONE_BOUNDARIES) - 1):
            fish_needed = zone_idx + 1
            zone_regions[zone_idx].connect(
                zone_regions[zone_idx + 1],
                rule=lambda state, n=fish_needed:
                    state.has("Progressive Fish", self.player, n)
            )

        # Place locations into zone regions.
        # With level shuffle the accessibility of each location depends on which
        # map slot holds that content, so we map content -> slot to find its zone.
        content_to_slot: List[int] = [0] * 60
        for slot, content in enumerate(self.level_shuffle):
            content_to_slot[content] = slot

        # The map is strictly linear: the game only unlocks slot N once slot N-1 is
        # cleared (see HandleBoundaryCheck in native/ff2ap_hooks/hooks/boundary_gate.cpp).
        # Level 58's content can't be cleared without Dash, so Dash gates not just that
        # level's own checks but everything sitting at a later map slot, wherever the
        # shuffle happens to have put that content.
        dash_slot = content_to_slot[DASH_REQUIRED_LEVEL_ID]
        # Same reasoning for Light: the earliest slot holding an angler level gates every
        # slot from there on.
        light_slot = (min(content_to_slot[lvl] for lvl in LIGHT_REQUIRED_LEVEL_IDS)
                      if self.options.powerupsanity else len(content_to_slot))
        # And for the Shrink Shroom: the earliest boss slot gates every slot from there on.
        # The final boss is always at slot 59, so the goal always needs it.
        shroom_slot = (min(content_to_slot[lvl] for lvl in BOSS_LEVEL_IDS)
                       if self.options.powerupsanity else len(content_to_slot))

        # Final zone -> Goal (requires all 10 fish, plus Dash: the boss sits at slot 59,
        # which is always past the dash-gated level)
        zone_regions[-1].connect(
            goal_region,
            rule=lambda state:
                state.has("Progressive Fish", self.player, PROGRESSIVE_FISH_COUNT)
                and state.has("Dash", self.player)
                and (light_slot >= len(content_to_slot) or state.has("Power-up: Light", self.player))
                and (shroom_slot >= len(content_to_slot)
                     or state.has("Power-up: Shrink Shroom", self.player))
        )

        for loc_name, loc_data in LOCATION_TABLE.items():
            slot        = content_to_slot[loc_data.level_id]
            slot_zone   = zone_for_level_id(slot)
            zone_region = zone_regions[slot_zone]
            location    = FF2Location(
                self.player, loc_name, loc_data.code, zone_region
            )
            zone_region.locations.append(location)
            required = []
            if slot >= dash_slot:
                required.append("Dash")
            if slot >= light_slot:
                required.append("Power-up: Light")
            if slot >= shroom_slot:
                required.append("Power-up: Shrink Shroom")
            if required:
                location.access_rule = lambda state, r=tuple(required): state.has_all(r, self.player)

        # Victory event
        victory_location = FF2Location(self.player, "Final Boss", None, goal_region)
        victory_location.place_locked_item(
            FF2Item("Victory", ItemClassification.progression, None, self.player)
        )
        goal_region.locations.append(victory_location)

    def set_rules(self) -> None:
        self.multiworld.completion_condition[self.player] = \
            lambda state: state.has("Victory", self.player)

    def fill_slot_data(self) -> Dict:
        data: Dict = {
            "death_link":      bool(self.options.death_link.value),
            "death_link_amnesty": int(self.options.death_link_amnesty.value),
            "zone_boundaries": ZONE_BOUNDARIES,
            "powerupsanity":    bool(self.options.powerupsanity.value),
            "frenzsanity":      bool(self.options.frenzsanity.value),
            # Marks seeds whose logic requires the Shrink Shroom for bosses. Older seeds
            # lack it, and the client then lets the shroom through on boss levels.
            "boss_shroom_logic": True,
        }
        if self.options.level_shuffle:
            data["level_shuffle"] = self.level_shuffle
        if self.options.player_fish_randomizer or self.options.enemy_fish_randomizer:
            data["player_fish_randomizer"] = bool(self.options.player_fish_randomizer.value)
            data["enemy_fish_randomizer"] = int(self.options.enemy_fish_randomizer.value)
            data["fish_seed"] = self.fish_seed
        return data
