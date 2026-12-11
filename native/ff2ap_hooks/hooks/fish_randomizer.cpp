#include "fish_randomizer.h"

#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "MinHook.h"
#include "../ipc.h"

// Stage::vf04 (0x410980) loads a stage in this order: parse the XML into spawn records,
// call Stage::vf30, have every spawn record build its visuals and actors (vf10), then fill
// in missing ranks from spawn size (0x405590). Hooking vf30 puts us exactly between parsing
// and building, when class, visual, behavior and size are all still plain fields.
//
// Rank (what can eat what) is independent of size in the game, so a swapped fish keeps the
// rank, food value, spawn counts and supply of the one it replaces. Only its looks, AI and
// size change, which is what keeps every stage beatable.
namespace hooks {
namespace {

constexpr uintptr_t kStageSetupOffset     = 0x146B0;   // Stage::vf30, ecx = stage, no args
constexpr uintptr_t kBuildVisualOffset    = 0x0E310;   // FishSpawn::vf4C, ecx = spawn, no args
constexpr uintptr_t kApplyToSpawnedOffset = 0x225A0;   // FishSpawn::ApplyToSpawned(Fish*), ret 4
constexpr uintptr_t kStringAssignOffset   = 0x48EE0;   // string::assign(const string&, pos, n)
constexpr uintptr_t kFindActorClassOffset = 0x85010;   // eax = registry, (const string*), ret 4
constexpr uintptr_t kActorRegistryOffset  = 0x1AC610;  // pointer to the registry

constexpr int STAGE_ID             = 0x1C;   // string, "stage12" / "bonus3"
constexpr int STAGE_PLAYER_SPAWNS  = 0x290;  // vector<PlayerSpawn*>
constexpr int STAGE_FISH_SPAWNS    = 0x2B0;  // vector<FishSpawn*>
constexpr int PLAYER_VISUAL        = 0x2C;   // string
constexpr int PLAYER_BEHAVIOR      = 0x48;   // string
constexpr int PLAYER_PHASES        = 0x68;   // vector<{float size; int food_goal}>
constexpr int SPAWN_ACTOR_CLASS    = 0x3C;   // RefPtr<ActorClassInfo>
constexpr int SPAWN_SIZE           = 0x40;   // float
constexpr int SPAWN_VISUAL         = 0x44;   // string
constexpr int SPAWN_BEHAVIOR       = 0x60;   // string
constexpr int SPAWN_SUPPLY         = 0xAC;   // int, > 0 when the stage has a finite count
constexpr int SPAWN_RANK           = 0x520;  // int, < 0 when the XML leaves it out

constexpr int SPAWN_STAGE          = 0x28;   // Stage*
constexpr int SPAWN_VISUAL_DATA    = 0x530;  // FishVisualData*, owned by this spawn alone
constexpr int STAGE_SIZE_UNIT      = 0x188;  // float
constexpr int DATA_SHAPES          = 0x58;   // map<string, RefPtr<Shape>>, already scaled
constexpr int FISH_VISUAL          = 0x124;  // FishVisual*
constexpr int VISUAL_FORWARD_SCALE = 0x160;  // float, 1 for every vanilla fish (see Detour_ApplyToSpawned)
constexpr int BOX_HALF_EXTENT      = 0x14;   // Vector2, half width and half height
constexpr uintptr_t kBoxVtableOffset = 0x155A3C;  // shape::Box

constexpr int kTiers = 4;  // ranks 0-2 are food for growth phases 1-3, rank 3 is a hazard

// MSVC 2005 layouts: both carry one leading word before the interesting fields.
struct GameString {
    uint32_t alloc;
    union {
        char buf[16];
        const char* ptr;
    };
    uint32_t size;
    uint32_t capacity;

    const char* c_str() const { return capacity < 16 ? buf : ptr; }
};
static_assert(sizeof(GameString) == 28, "must match the game's std::string");

struct GameVector {
    uint32_t alloc;
    uintptr_t first;
    uintptr_t last;
    uintptr_t end;
};

struct Phase {
    float size;
    int food_goal;
};

// ActorClassInfo vtables (RTTI-confirmed), which identify a spawn's actor class. Only these
// classes are swapped. Left alone on purpose: bosses, poison fish (curing poison needs an
// item), golden fish, glow fish, jellyfish, and everything that lives above the water.
enum ActorClass { kAIFish, kCuttleFish, kPufferFish, kBarracuda, kActorClassCount };
struct ActorClassDef {
    const char* name;
    uintptr_t info_vtable_offset;
};
constexpr ActorClassDef kActorClasses[kActorClassCount] = {
    {"AIFish", 0x14E1C0},
    {"CuttleFish", 0x14E528},
    {"PufferFish", 0x14E1E0},
    {"Barracuda", 0x14E4C8},
};

// Model sizes in fishes.xml are not comparable across species, so equal spawn sizes look very
// different. These are measured from the drawn sprites instead (averaged over the swim
// animation), all per unit of spawn size: `extent` is the square root of the opaque area,
// `length` and `height` are the opaque bounds. Hitboxes are no substitute for `extent`: the
// cuttlefish's is far bigger than the fish, so anything replacing one came out looking like
// the next tier up. By `extent`, every vanilla stage has its tiers in strict size order.
enum Model {
    kHerring, kBoxFish, kMinnow, kTuna, kPompano, kJohnDory, kCuttle, kPuffer, kCod, kLion,
    kHumpHead, kLeopardShark, kMarlin, kBarracudaModel, kOrca, kGreatWhite, kButterflyFish,
    kQueenTrigger, kAngler, kModelCount
};
struct SpriteSize {
    float extent;
    float length;
    float height;
};
constexpr SpriteSize kSprite[kModelCount] = {
    {1.20f, 2.45f, 1.15f},  // herring
    {1.25f, 2.22f, 1.06f},  // boxFish
    {1.38f, 2.48f, 1.32f},  // minnow
    {1.50f, 3.30f, 1.73f},  // tuna
    {2.13f, 3.94f, 2.78f},  // pompano
    {1.42f, 2.11f, 2.35f},  // johnDory
    {2.69f, 6.80f, 2.01f},  // cuttleFish
    {1.77f, 2.76f, 1.75f},  // puffer
    {2.91f, 5.15f, 2.81f},  // cod
    {1.98f, 3.12f, 2.70f},  // lionFish
    {2.61f, 4.46f, 2.17f},  // humpHead
    {2.07f, 5.32f, 1.95f},  // leopardShark
    {1.61f, 3.87f, 2.37f},  // marlin
    {1.74f, 3.87f, 1.67f},  // barracuda
    {1.37f, 3.37f, 1.21f},  // orca
    {2.64f, 6.21f, 2.39f},  // greatWhite
    {1.91f, 2.67f, 1.97f},  // butterflyFish
    {2.13f, 4.32f, 3.31f},  // queenTrigger
    {2.47f, 4.28f, 3.60f},  // angler
};

// The leopard shark (the striped one players call a tiger shark) is far longer than anything
// that could replace it, so whatever does is stretched to fill the same space and is given
// its exact hitboxes: half extents from fishes.xml over its model size of 90.
struct Extent2 {
    float x;
    float y;
};
constexpr Extent2 kSharkBody  = {185.0f / 90.0f, 49.0f / 90.0f};
constexpr Extent2 kSharkMouth = {42.0f / 90.0f, 34.0f / 90.0f};

// One row per fish the vanilla stages spawn. `tier_size` is the size vanilla uses for it at
// each rank, 0 where it never appears at that rank. `behaviors` are the AIs vanilla gives it.
struct Species {
    const char* visual;
    Model model;
    ActorClass actor;
    float tier_size[kTiers];
    std::vector<const char*> behaviors;
};

const std::vector<Species>& AllSpecies() {
    static const std::vector<Species> kSpecies = {
        {"herring", kHerring, kAIFish, {0.9f, 0, 0, 0}, {"Herring", "BasicSchool", "FlyBySchool"}},
        {"boxFishYellow", kBoxFish, kAIFish, {1.0f, 0, 0, 0}, {"Herring", "BasicSchool", "FlyBySchool"}},
        {"boxFishRed", kBoxFish, kAIFish, {1.0f, 0, 0, 0}, {"Herring", "FlyBySchool", "FlyBySchoolFast"}},
        {"minnowBrown", kMinnow, kAIFish, {0.9f, 0, 0, 0}, {"Herring", "FlyBySchool"}},
        {"cuttleFish", kCuttle, kCuttleFish, {0.7f, 0, 0, 0}, {"CuttleFishBehavior"}},
        {"puffer", kPuffer, kPufferFish, {1.0f, 0, 0, 0}, {"PufferFish"}},
        {"tunaBlue", kTuna, kAIFish, {1.0f, 2.2f, 3.5f, 0},
         {"GenericChase", "MediumChase", "FlyByFish", "Herring", "FlyBySchool", "MinnowSmall", "SlowFlyby"}},
        {"pompanoRed", kPompano, kAIFish, {1.0f, 1.6f, 2.15f, 0},
         {"GenericChase", "MediumChase", "FlyByFish", "MinnowSmall", "SlowFlyby"}},
        {"pompano", kPompano, kAIFish, {0, 0, 2.2f, 0},
         {"SurgeonMedium", "GenericChase", "MinnowSmall", "FlyByFish"}},
        {"johnDoryBlue", kJohnDory, kAIFish, {1.8f, 2.35f, 0, 0}, {"GenericChase", "FlyByFish", "Herring"}},
        {"johnDoryGreen", kJohnDory, kAIFish, {0, 2.5f, 3.5f, 0},
         {"GenericChase", "GenericWander", "Herring", "FlyByFish"}},
        {"basicCod", kCod, kAIFish, {0, 1.2f, 0, 0},
         {"GenericWander", "SlowFlyby", "FlyByFish", "GenericChase", "SurgeonMedium", "MinnowSmall"}},
        {"redCod", kCod, kAIFish, {0, 1.2f, 0, 0}, {"GenericChase", "FlyByFish"}},
        {"blueCod", kCod, kAIFish, {0, 1.16f, 1.7f, 0},
         {"GenericWander", "FlyByFish", "MediumChase", "GenericChase"}},
        {"lionRainbow", kLion, kAIFish, {0, 1.7f, 0, 0}, {"GenericWander", "GenericChase"}},
        {"lionYellow", kLion, kAIFish, {0, 0, 2.75f, 0},
         {"GenericWander", "Herring", "SlowFlyby", "FlyByFish"}},
        {"humpHeadRed", kHumpHead, kAIFish, {0, 1.2f, 1.9f, 0},
         {"GenericWander", "FlyByFish", "GenericChase", "MediumChase"}},
        {"humpHead", kHumpHead, kAIFish, {0, 0, 2.0f, 0},
         {"GenericWander", "Herring", "SlowFlyby", "GenericChase", "FlyByFish"}},
        {"marlinBlue", kMarlin, kAIFish, {0, 3.0f, 3.5f, 0},
         {"GenericChase", "Herring", "MediumChase", "FlyByFish"}},
        {"leopardShark", kLeopardShark, kAIFish, {0, 2.5f, 3.2f, 4.0f},
         {"SlowFlyby", "FlyByFish", "Herring", "GenericChase"}},
        {"orcaPlain", kOrca, kAIFish, {0, 0, 5.7f, 6.0f},
         {"MinnowSmall", "GenericChase", "FlyByFish", "SlowBarracuda", "SlowFlyby"}},
        {"greatWhite", kGreatWhite, kAIFish, {0, 0, 0, 2.5f}, {"FlyByFish"}},
        // Vanilla uses a plain AIFish for edible barracudas and the hunting Barracuda class
        // (which can't simply be eaten) only as a hazard. See Eligible().
        {"barracudaBlue", kBarracudaModel, kAIFish, {0, 3.0f, 0, 0}, {"FlyByFishFast", "FlyByFish"}},
        {"barracudaBlue", kBarracudaModel, kBarracuda, {0, 0, 0, 4.0f}, {"SlowBarracuda", "Barracuda"}},
    };
    return kSpecies;
}

// The great white's vanilla behavior name (AngelPlayer) doesn't match its entry in
// fishes.xml, so it gets LionPlayer here: an otherwise unused player behavior with the same
// numbers every non-angler player fish has.
struct PlayerFishDef {
    const char* visual;
    const char* behavior;
    Model model;
};
constexpr PlayerFishDef kPlayerFish[] = {
    {"butterflyFish", "ButterflyPlayer", kButterflyFish},
    {"queenTrigger", "QueenPlayer", kQueenTrigger},
    {"angler", "AnglerPlayer", kAngler},
    {"pompano", "PompanoPlayer", kPompano},
    {"humpHead", "HumpHeadPlayer", kHumpHead},
    {"greatWhite", "LionPlayer", kGreatWhite},
};

enum EnemyMode { kEnemyOff = 0, kEnemyType = 1, kEnemyTypeAndSize = 2 };
struct Config {
    bool player = false;
    int enemy = kEnemyOff;
    uint32_t seed = 0;
};

std::mutex g_config_mutex;  // written by the IPC thread, read by the stage loader
Config g_config;
uintptr_t g_base = 0;
void* g_original = nullptr;

struct SharkFit {
    float stretch;     // extra horizontal scale for the sprite
    float shark_size;  // spawn size of the shark being replaced
};
// Spawns standing in for a leopard shark, in the stage loaded last. Filled by the stage
// loader thread, read by the game thread as fish spawn.
std::mutex g_fits_mutex;
std::map<uintptr_t, SharkFit> g_fits;

using BuildVisualFn    = void(__thiscall*)(uintptr_t spawn);
using ApplyToSpawnedFn = void(__thiscall*)(uintptr_t spawn, uintptr_t fish);
BuildVisualFn g_original_build_visual       = nullptr;
ApplyToSpawnedFn g_original_apply_to_spawned = nullptr;

// Own generator rather than <random>: the standard distributions may differ between
// toolchains, and the result has to be the same for a given seed forever.
class Rng {
public:
    Rng(uint32_t seed, const std::string& stage_id, const char* stream) {
        state_ = 0xCBF29CE484222325ull;  // FNV-1a
        for (int i = 0; i < 4; ++i) {
            Mix(static_cast<unsigned char>(seed >> (i * 8)));
        }
        for (char c : stage_id) {
            Mix(static_cast<unsigned char>(c));
        }
        Mix(0);
        for (const char* p = stream; *p; ++p) {
            Mix(static_cast<unsigned char>(*p));
        }
    }

    size_t Below(size_t n) {  // n > 0
        uint64_t z = (state_ += 0x9E3779B97F4A7C15ull);  // splitmix64
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return static_cast<size_t>((z ^ (z >> 31)) % n);
    }

private:
    void Mix(unsigned char byte) { state_ = (state_ ^ byte) * 0x100000001B3ull; }
    uint64_t state_;
};

template <typename T>
T& Field(uintptr_t obj, int offset) {
    return *reinterpret_cast<T*>(obj + offset);
}

std::string ReadString(uintptr_t obj, int offset) {
    const GameString& s = Field<GameString>(obj, offset);
    return std::string(s.c_str(), s.size);
}

// `text` must outlive the returned value.
GameString Borrow(const char* text) {
    GameString s{};
    s.size = static_cast<uint32_t>(strlen(text));
    if (s.size < 16) {
        memcpy(s.buf, text, s.size + 1);
        s.capacity = 15;
    } else {
        s.ptr = text;
        s.capacity = s.size;
    }
    return s;
}

// Goes through the game's own assign so any heap buffer belongs to the game's allocator.
void WriteString(uintptr_t obj, int offset, const char* text) {
    using AssignFn = void*(__thiscall*)(void* self, const GameString* src, uint32_t pos, uint32_t n);
    const GameString src = Borrow(text);
    reinterpret_cast<AssignFn>(g_base + kStringAssignOffset)(
        &Field<GameString>(obj, offset), &src, 0, 0xFFFFFFFFu);
}

uintptr_t FindActorClass(const char* name) {
    const GameString key = Borrow(name);
    const GameString* key_ptr = &key;
    const uintptr_t registry = *reinterpret_cast<uintptr_t*>(g_base + kActorRegistryOffset);
    const uintptr_t fn = g_base + kFindActorClassOffset;
    uintptr_t result = 0;
    if (!registry) {
        return 0;
    }
    __asm {
        mov ecx, fn
        mov eax, registry
        push key_ptr
        call ecx
        mov result, eax
    }
    return result;
}

// slot 0 = AddRef, slot 1 = Release, on the virtually inherited engine::Interface base.
// Same lookup the game's RefPtr_Assign (0x424550) does.
void CallInterface(uintptr_t obj, int slot) {
    using Fn = void(__thiscall*)(void* self);
    const uintptr_t vbtable = Field<uintptr_t>(obj, 4);
    const uintptr_t iface = obj + 4 + Field<int32_t>(vbtable, 4);
    reinterpret_cast<Fn*>(Field<uintptr_t>(iface, 0))[slot](reinterpret_cast<void*>(iface));
}

int ActorClassOf(uintptr_t spawn) {
    const uintptr_t info = Field<uintptr_t>(spawn, SPAWN_ACTOR_CLASS);
    if (info) {
        const uintptr_t vtable = Field<uintptr_t>(info, 0) - g_base;
        for (int i = 0; i < kActorClassCount; ++i) {
            if (vtable == kActorClasses[i].info_vtable_offset) {
                return i;
            }
        }
    }
    return -1;
}

bool SetActorClass(uintptr_t spawn, ActorClass actor) {
    if (ActorClassOf(spawn) == actor) {
        return true;
    }
    const uintptr_t info = FindActorClass(kActorClasses[actor].name);
    if (!info) {
        return false;
    }
    uintptr_t& slot = Field<uintptr_t>(spawn, SPAWN_ACTOR_CLASS);
    const uintptr_t old = slot;
    CallInterface(info, 0);
    slot = info;
    if (old) {
        CallInterface(old, 1);
    }
    return true;
}

std::vector<uintptr_t> ReadPointers(uintptr_t obj, int offset) {
    const GameVector& v = Field<GameVector>(obj, offset);
    if (!v.first) {
        return {};
    }
    return std::vector<uintptr_t>(reinterpret_cast<uintptr_t*>(v.first),
                                  reinterpret_cast<uintptr_t*>(v.last));
}

bool IsSchool(const std::string& behavior) {
    return behavior.find("School") != std::string::npos;
}

bool Eligible(const Species& s, int mode, int tier) {
    if (mode == kEnemyType) {
        return s.tier_size[tier] > 0;
    }
    // Any fish at any size, but the hunting barracuda stays out of the food tiers, and takes
    // the edible one's place among the hazards.
    return s.model != kBarracudaModel || (s.actor == kBarracuda) == (tier == kTiers - 1);
}

// Prefer schooling AI where the replaced fish schooled and solitary AI where it didn't, so
// spawn counts tuned for one aren't used with the other.
const char* PickBehavior(const Species& s, bool school, Rng& rng) {
    std::vector<const char*> matching;
    for (const char* b : s.behaviors) {
        if (IsSchool(b) == school) {
            matching.push_back(b);
        }
    }
    const std::vector<const char*>& pool = matching.empty() ? s.behaviors : matching;
    return pool[rng.Below(pool.size())];
}

const PlayerFishDef* FindPlayerFish(const std::string& visual) {
    for (const PlayerFishDef& p : kPlayerFish) {
        if (visual == p.visual) {
            return &p;
        }
    }
    return nullptr;
}

const Species* FindSpecies(const std::string& visual, int actor) {
    for (const Species& s : AllSpecies()) {
        if (s.actor == actor && visual == s.visual) {
            return &s;
        }
    }
    return nullptr;
}

// The game's own rule for spawns without a rank (0x48FD60): how many of the player's phase
// sizes are smaller than the spawn. It would run after us, on sizes we've changed, so settle
// it now on the vanilla numbers.
void ResolveRanks(uintptr_t player, const std::vector<uintptr_t>& spawns) {
    const GameVector& phases = Field<GameVector>(player, PLAYER_PHASES);
    for (uintptr_t spawn : spawns) {
        int& rank = Field<int>(spawn, SPAWN_RANK);
        if (rank >= 0) {
            continue;
        }
        rank = 0;
        for (auto* p = reinterpret_cast<Phase*>(phases.first);
             p != reinterpret_cast<Phase*>(phases.last); ++p) {
            if (p->size < Field<float>(spawn, SPAWN_SIZE)) {
                ++rank;
            }
        }
    }
}

void RandomizePlayer(uintptr_t player, const std::vector<uintptr_t>& spawns, const Config& config,
                     const std::string& stage_id) {
    const PlayerFishDef* current = FindPlayerFish(ReadString(player, PLAYER_VISUAL));
    if (!current) {
        return;  // the alien cheat is active, leave it be
    }
    // With vanilla enemies, don't put the player in a fish identical to one of them. With
    // random enemies it's the enemies that steer clear of the player's fish instead.
    std::set<std::string> taken;
    if (config.enemy == kEnemyOff) {
        for (uintptr_t spawn : spawns) {
            taken.insert(ReadString(spawn, SPAWN_VISUAL));
        }
    }
    std::vector<const PlayerFishDef*> pool;
    for (const PlayerFishDef& p : kPlayerFish) {
        if (!taken.count(p.visual)) {
            pool.push_back(&p);
        }
    }
    Rng rng(config.seed, stage_id, "player");
    const PlayerFishDef* pick = pool[rng.Below(pool.size())];
    if (pick == current) {
        return;
    }
    WriteString(player, PLAYER_VISUAL, pick->visual);
    WriteString(player, PLAYER_BEHAVIOR, pick->behavior);
    const GameVector& phases = Field<GameVector>(player, PLAYER_PHASES);
    const float scale = kSprite[current->model].extent / kSprite[pick->model].extent;
    for (auto* p = reinterpret_cast<Phase*>(phases.first);
         p != reinterpret_cast<Phase*>(phases.last); ++p) {
        p->size *= scale;
    }
}

// Spawn size for `to` in place of a fish of `size`, for "type" mode: the size vanilla uses for
// it at that tier, kept near the replaced fish (some stages run at a much larger scale than
// others) and clear of the neighboring tiers, so size still tells you what you can eat.
struct TierBand {
    float lo = 0;  // smallest and largest vanilla extent at this rank, 0 when unused
    float hi = 0;
};

float TypeModeSize(const Species& to, float matched, int rank, const TierBand (&bands)[kTiers]) {
    const float extent = kSprite[to.model].extent;
    float lo = matched * 0.8f;
    float hi = matched * 1.25f;
    for (int below = rank - 1; below >= 0; --below) {
        if (bands[below].hi > 0) {
            lo = std::max(lo, std::sqrt(bands[below].hi * bands[rank].lo) * 1.04f / extent);
            break;
        }
    }
    for (int above = rank + 1; above < kTiers; ++above) {
        if (bands[above].hi > 0) {
            hi = std::min(hi, std::sqrt(bands[rank].hi * bands[above].lo) / 1.04f / extent);
            break;
        }
    }
    return std::max(lo, std::min(hi, to.tier_size[rank]));
}

void RandomizeEnemies(uintptr_t player, const std::vector<uintptr_t>& spawns, const Config& config,
                      const std::string& stage_id) {
    Rng rng(config.seed, stage_id, "enemy");
    const PlayerFishDef* player_fish = FindPlayerFish(ReadString(player, PLAYER_VISUAL));
    const int player_model = player_fish ? player_fish->model : -1;
    std::set<int> used_models;

    TierBand bands[kTiers];
    for (uintptr_t spawn : spawns) {
        const Species* s = FindSpecies(ReadString(spawn, SPAWN_VISUAL), ActorClassOf(spawn));
        const int rank = Field<int>(spawn, SPAWN_RANK);
        if (!s || rank >= kTiers) {
            continue;
        }
        const float extent = Field<float>(spawn, SPAWN_SIZE) * kSprite[s->model].extent;
        TierBand& band = bands[rank];
        band.lo = band.hi > 0 ? std::min(band.lo, extent) : extent;
        band.hi = std::max(band.hi, extent);
    }

    // Every spawn of one fish at one rank becomes the same new fish.
    std::map<std::pair<const Species*, int>, const Species*> mapping;

    for (uintptr_t spawn : spawns) {
        const int actor = ActorClassOf(spawn);
        const Species* from = FindSpecies(ReadString(spawn, SPAWN_VISUAL), actor);
        const int rank = Field<int>(spawn, SPAWN_RANK);
        if (!from || rank >= kTiers) {
            continue;
        }
        // A barracuda that isn't a hazard is a stage's objective (level 28's tail biting).
        if (actor == kBarracuda && (rank != kTiers - 1 || Field<int>(spawn, SPAWN_SUPPLY) > 0)) {
            continue;
        }

        const Species*& to = mapping[{from, rank}];
        if (!to) {
            // Choose the kind of fish first, then its coloring, so recolors don't weigh more.
            std::set<int> models;
            std::set<int> unused;
            for (const Species& s : AllSpecies()) {
                if (Eligible(s, config.enemy, rank) && s.model != from->model &&
                    s.model != player_model) {
                    models.insert(s.model);
                    if (!used_models.count(s.model)) {
                        unused.insert(s.model);
                    }
                }
            }
            // Repeats only happen when a small tier runs out of fish not yet in the stage.
            const std::set<int>& choices = unused.empty() ? models : unused;
            auto it = choices.begin();
            std::advance(it, rng.Below(choices.size()));
            const int model = *it;
            used_models.insert(model);

            std::vector<const Species*> colors;
            for (const Species& s : AllSpecies()) {
                if (s.model == model && Eligible(s, config.enemy, rank)) {
                    colors.push_back(&s);
                }
            }
            to = colors[rng.Below(colors.size())];
        }

        const char* behavior = PickBehavior(*to, IsSchool(ReadString(spawn, SPAWN_BEHAVIOR)), rng);
        if (!SetActorClass(spawn, to->actor)) {
            continue;
        }
        float& size = Field<float>(spawn, SPAWN_SIZE);
        const SpriteSize& old_sprite = kSprite[from->model];
        const SpriteSize& new_sprite = kSprite[to->model];
        if (from->model == kLeopardShark) {
            const float fitted = size * old_sprite.height / new_sprite.height;
            const float stretch = (size * old_sprite.length) / (fitted * new_sprite.length);
            {
                std::lock_guard<std::mutex> lock(g_fits_mutex);
                g_fits[spawn] = {stretch, size};
            }
            size = fitted;
        } else {
            const float matched = size * old_sprite.extent / new_sprite.extent;
            size = config.enemy == kEnemyType ? TypeModeSize(*to, matched, rank, bands) : matched;
        }
        WriteString(spawn, SPAWN_VISUAL, to->visual);
        WriteString(spawn, SPAWN_BEHAVIOR, behavior);
    }
}

extern "C" void __cdecl RandomizeStage(uintptr_t stage) {
    {
        // Must happen for every stage, menus included: the old spawns' addresses get reused.
        std::lock_guard<std::mutex> lock(g_fits_mutex);
        g_fits.clear();
    }
    Config config;
    {
        std::lock_guard<std::mutex> lock(g_config_mutex);
        config = g_config;
    }
    if (!config.player && config.enemy == kEnemyOff) {
        return;
    }
    const std::string stage_id = ReadString(stage, STAGE_ID);
    const std::vector<uintptr_t> players = ReadPointers(stage, STAGE_PLAYER_SPAWNS);
    if (players.empty()) {
        return;  // menu and screensaver stages
    }
    const std::vector<uintptr_t> spawns = ReadPointers(stage, STAGE_FISH_SPAWNS);

    ResolveRanks(players[0], spawns);
    if (config.player) {
        RandomizePlayer(players[0], spawns, config, stage_id);
    }
    if (config.enemy != kEnemyOff) {
        RandomizeEnemies(players[0], spawns, config, stage_id);
    }
}

// Naked because all we need is ecx, and every register has to survive for the original.
__declspec(naked) void Detour_StageSetup() {
    __asm {
        pushad
        push ecx
        call RandomizeStage
        add esp, 4
        popad
        jmp dword ptr [g_original]
    }
}

bool FindFit(uintptr_t spawn, SharkFit& out) {
    std::lock_guard<std::mutex> lock(g_fits_mutex);
    const auto it = g_fits.find(spawn);
    if (it == g_fits.end()) {
        return false;
    }
    out = it->second;
    return true;
}

// MSVC 2005 std::map<string, RefPtr<Shape>> node.
struct ShapeNode {
    ShapeNode* left;
    ShapeNode* parent;
    ShapeNode* right;
    GameString key;
    uintptr_t shape;
    char color;
    char is_nil;
};

void FitShapes(const ShapeNode* node, const SharkFit& fit, float unit) {
    if (!node || node->is_nil) {
        return;
    }
    FitShapes(node->left, fit, unit);
    FitShapes(node->right, fit, unit);
    if (!node->shape || Field<uintptr_t>(node->shape, 0) != g_base + kBoxVtableOffset) {
        return;
    }
    Extent2& half = Field<Extent2>(node->shape, BOX_HALF_EXTENT);
    const std::string role(node->key.c_str(), node->key.size);
    const float scale = fit.shark_size * unit;
    if (role == "body") {
        half = {kSharkBody.x * scale, kSharkBody.y * scale};
    } else if (role == "mouth") {
        half = {kSharkMouth.x * scale, kSharkMouth.y * scale};
    } else {
        half.x *= fit.stretch;
    }
}

// Each spawn builds its own copy of its fish's scaled hitboxes here. Only widths need
// changing: the game multiplies hitbox centers by the sprite's own horizontal scale every
// frame (0x439C40), so those follow the stretch by themselves.
void __fastcall Detour_BuildVisual(uintptr_t spawn) {
    g_original_build_visual(spawn);
    SharkFit fit;
    if (!FindFit(spawn, fit)) {
        return;
    }
    const uintptr_t data = Field<uintptr_t>(spawn, SPAWN_VISUAL_DATA);
    const uintptr_t stage = Field<uintptr_t>(spawn, SPAWN_STAGE);
    if (data && stage) {
        const auto* head = Field<const ShapeNode*>(data, DATA_SHAPES + 4);
        FitShapes(head ? head->parent : nullptr, fit, Field<float>(stage, STAGE_SIZE_UNIT));
    }
}

// The original reloads the sprite's forward-axis scale from the shared model info on every
// spawn, so this multiplies a fresh value each time. The game mirrors, turns and offsets
// attachments through this same field.
void __fastcall Detour_ApplyToSpawned(uintptr_t spawn, void* /*edx*/, uintptr_t fish) {
    g_original_apply_to_spawned(spawn, fish);
    SharkFit fit;
    if (!FindFit(spawn, fit)) {
        return;
    }
    if (const uintptr_t visual = Field<uintptr_t>(fish, FISH_VISUAL)) {
        Field<float>(visual, VISUAL_FORWARD_SCALE) *= fit.stretch;
    }
}

bool Hook(uintptr_t offset, void* detour, void** original) {
    void* target = reinterpret_cast<void*>(g_base + offset);
    return MH_CreateHook(target, detour, original) == MH_OK && MH_EnableHook(target) == MH_OK;
}

void HandleLine(const std::string& line) {
    constexpr char kPrefix[] = "FISH_RANDOMIZER ";
    if (line.rfind(kPrefix, 0) != 0) {
        return;
    }
    std::istringstream in(line.substr(sizeof(kPrefix) - 1));
    int player = 0;
    Config config;
    if (!(in >> player >> config.enemy >> config.seed) || config.enemy < kEnemyOff ||
        config.enemy > kEnemyTypeAndSize) {
        return;  // malformed line, keep the previous settings
    }
    config.player = player != 0;
    {
        std::lock_guard<std::mutex> lock(g_config_mutex);
        g_config = config;
    }
    if (config.player || config.enemy != kEnemyOff) {
        static const char* const kModes[] = {"off", "type", "type_and_size"};
        ipc::Log(std::string("Fish randomizer: player ") + (config.player ? "on" : "off") +
                 ", enemies " + kModes[config.enemy] + " (applies from the next level load)");
    }
}

}  // namespace

bool InstallFishRandomizer() {
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    ipc::RegisterHandler(HandleLine);

    // Stage setup last: it's what makes the other two do anything.
    return Hook(kBuildVisualOffset, reinterpret_cast<void*>(&Detour_BuildVisual),
                reinterpret_cast<void**>(&g_original_build_visual)) &&
           Hook(kApplyToSpawnedOffset, reinterpret_cast<void*>(&Detour_ApplyToSpawned),
                reinterpret_cast<void**>(&g_original_apply_to_spawned)) &&
           Hook(kStageSetupOffset, reinterpret_cast<void*>(&Detour_StageSetup), &g_original);
}

}  // namespace hooks
