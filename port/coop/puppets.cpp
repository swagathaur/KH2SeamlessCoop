#include "puppets.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include "game_state.h"
#include "guest_call.h"
#include "hle_call.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_pad_host.h"

namespace kh2puppets
{
void requestPreload(uint32_t entryId);
namespace
{
void preload(uint32_t entryId, std::function<void()> requested);
constexpr size_t kMaxPuppets = 2;

struct Slot
{
    bool active = false;
    bool spawned = false;  // we created the object (and must remove it)
    bool pending = false;  // spawn job queued, object not known yet
    bool spawnPosted = false;
    uint32_t entry = 0;
    double loadAt = 0;     // spawn mode: when the model load was requested (the job ran)
    bool loadRequested = false;
    uint8_t playerId = 0;
    uint16_t motion = 0xFFFF; // last motion we started on it
    int sinceMotion = 0;      // updates since then
    uint32_t object = 0;
    char name[33] = {};
    float pos[3] = {0, 0, 0};
    float yaw = 0;
    uint32_t gen = 0;            // which spawn its jobs belong to
    uint8_t world = 0, room = 0; // where it was asked for
};
uint32_t g_gen = 0;

std::mutex g_mutex;
Slot g_slots[kMaxPuppets];

double now()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}
std::atomic<bool> g_enabled{true};
std::atomic<bool> g_any{false};
std::atomic<bool> g_anyOverride{false};
std::vector<Override> g_overrides[4]; // per channel, under g_mutex
PS2Runtime::RecompiledFunction g_buildMatrix = nullptr;
constexpr uint32_t kObjFactory = 0x0016F000; // OBJ* (entry id, const FVector* pos, float yaw in $f12)
constexpr uint32_t kMotionChange = 0x0017F540; // YS::MOTION::change(MOTION* = obj+0x140, int id, float blend, float start)
constexpr uint32_t kVtableLeave = 0x20; // obj->vtable[+0x20](obj): leave (what trap_obj_leave_force calls)
std::atomic<Mode> g_mode{Mode::Spawn};

bool ensurePrivateTable(uint8_t *rdram);

// Spawning, as a guest job (one call per frame): allocate a spawn record and
// an empty unit group from the room's heap (AREA::Alloc; what a room's spawn
// list would give YS::UNIT_DATA_OBJ::appear), call the object factory, and
// finish the object with its setup method (vtable +0x38). The factory
// stores the newest object where GetPlayer() reads (the player is simply
// created last when a room loads), so that pointer is put back.
//
// `wanted` is asked before each step that changes the game: a job queued in
// one room can run in the next (jobs wait while the player is away, as in a
// cutscene or a load), and a spawn nobody wants any more stops there (done
// gets 0) instead of making an object nobody follows.
// Spawn records and groups (0x40 each) for spawned objects: 32 pairs in the
// gap below the runtime's heap (0x01E4F000-0x01E50000; see kPrivateTable).
constexpr uint32_t kSpawnPool = 0x01E4F000u, kSpawnPoolSlots = 32, kSpawnSlotSize = 0x80;
uint32_t g_spawnPoolNext = 0;
// A slot no live object refers to (+0x818 group, +0x81C record), or 0.
uint32_t freeSpawnSlot(const uint8_t *rdram)
{
    const std::vector<kh2state::ActorInfo> actors = kh2state::actors(rdram);
    for (uint32_t n = 0; n < kSpawnPoolSlots; ++n)
    {
        const uint32_t slot = kSpawnPool + ((g_spawnPoolNext + n) % kSpawnPoolSlots) * kSpawnSlotSize;
        bool used = false;
        for (const kh2state::ActorInfo &a : actors)
        {
            uint32_t g = 0, r = 0;
            std::memcpy(&g, rdram + ((a.address + 0x818) & 0x01FFFFFFu), 4);
            std::memcpy(&r, rdram + ((a.address + 0x81C) & 0x01FFFFFFu), 4);
            used = used || (g >= slot && g < slot + kSpawnSlotSize) || (r >= slot && r < slot + kSpawnSlotSize);
        }
        if (!used)
        {
            g_spawnPoolNext = (g_spawnPoolNext + n + 1) % kSpawnPoolSlots;
            return slot;
        }
    }
    return 0;
}

// The room's own spawn record of an entry and serial (its spawn list, as the
// area read it in), or 0. A copy is made from it, as the game makes the
// enemy: its arguments (UNIT_DATA_OBJ +0x1C on) choose what it is. Made
// from a blank record, an enemy that needs them (N_EX610_BTL2 of
// TT36_WORK_FIGURE, argument 1 = 2) was made without a battle sheet: never
// followed, never killed, the host's wave missing here.
uint32_t roomSpawnRecord(const uint8_t *rdram, uint32_t entry, int16_t serial)
{
    static std::map<uint32_t, uint32_t> found; // (entry << 16 | serial) -> record
    const uint32_t key = entry << 16 | uint16_t(serial);
    const auto matches = [&](uint32_t a) {
        uint32_t v;
        int16_t s;
        std::memcpy(&v, rdram + a, 4);
        std::memcpy(&s, rdram + a + 0x1E, 2);
        if (v != entry || s != serial)
            return false;
        if (a >= kSpawnPool && a < kSpawnPool + kSpawnPoolSlots * kSpawnSlotSize)
            return false; // (ours: a copy's)
        float f[6];
        std::memcpy(f, rdram + a + 4, sizeof(f));
        for (float x : f)
            if (!std::isfinite(x) || std::fabs(x) > 1e6f)
                return false;
        return true;
    };
    if (auto it = found.find(key); it != found.end() && matches(it->second))
        return it->second;
    for (uint32_t a = 0x00100000u; a + 0x40 <= 0x01E00000u; a += 4)
        if (rdram[a] == (entry & 0xFF) && matches(a))
        {
            found[key] = a;
            return a;
        }
    return 0;
}

// Our own player's data a spawned object can write (kept and put back): the
// party slot's form part (Slot1 +0x188-0x268: form, its level, abilities;
// not HP or MP) and the player's motion set names (0x01C60880-0x01C608C0).
// The game's globals that hold "the player" (its data and the party
// system's): a player-class object being made takes them over, more than the
// ones update() gives back each frame; any that held our player before and
// hold the new object after go back to our player.
const std::pair<uint32_t, uint32_t> kPlayerGlobals[3] = {{0x00340000u, 0x40000u},
                                                         {0x01C5F000u, 0x11000u},
                                                         {0x01F00000u, 0x20000u}};
const std::pair<uint32_t, uint32_t> kKeptOnSpawn[2] = {{kh2state::addr::Slot1 + 0x188, 0x268 - 0x188},
                                                       {0x01C60880u, 0x40}};

uint32_t entryRecord(const uint8_t *rdram, uint32_t id);

// The Keyblade entry standing in for our own while a look is read or made
// (0: none), and our own as get_weapon_entry last gave it.
std::atomic<uint32_t> g_weaponFor{0};
std::atomic<uint32_t> g_ownWeapon{0};
constexpr uint32_t kGetWeaponEntry = 0x0016F6A0; // YS::OBJENTRY::get_weapon_entry(int) const
PS2Runtime::RecompiledFunction g_getWeaponEntry = nullptr;
void weaponEntryHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t rec = getRegU32(ctx, 4), slot = getRegU32(ctx, 5);
    if (!kh2::callOriginalReturned(g_getWeaponEntry, rdram, ctx, runtime, kGetWeaponEntry))
        return;
    // (The main one, slot 0, of a Sora look: a form's second Keyblade is the
    // form's own.)
    const uint32_t got = getRegU32(ctx, 2);
    if (slot != 0 || !got || rec < 0x00100000u || rec >= 0x02000000u ||
        std::memcmp(rdram + rec + 8, "P_EX1", 5) != 0)
        return;
    if (const uint32_t stand = g_weaponFor.load(std::memory_order_relaxed))
        setReturnU32(ctx, stand);
    else
        g_ownWeapon.store(got, std::memory_order_relaxed);
}

void postSpawn(uint32_t entry, const float pos[3], float yaw, std::function<void(uint32_t obj)> done,
               std::function<bool(const uint8_t *)> wanted = {}, int32_t serial = -1, uint16_t weapon = 0)
{
    constexpr uint32_t kAreaAlloc = 0x001050D8;
    constexpr uint32_t kVtableSetup = 0x38;
    struct State
    {
        int step = 0;
        uint32_t unit = 0, group = 0, obj = 0, player = 0;
        std::vector<uint8_t> kept[2]; // kKeptOnSpawn as it was before the object was made
        std::vector<uint8_t> globals[3]; // kPlayerGlobals as they were
        float pos[3];
        float yaw;
    };
    auto st = std::make_shared<State>();
    std::memcpy(st->pos, pos, sizeof(st->pos));
    st->yaw = yaw;
    kh2guest::post([st, entry, done, wanted, serial, weapon](const kh2guest::Env &env, uint32_t result, bool) -> std::optional<kh2guest::Call> {
        if (st->step == 0)
            ensurePrivateTable(env.rdram); // the game looks the entry up by id
        if (st->step <= 2 && wanted && !wanted(env.rdram))
        {
            std::printf("[puppets] spawn of entry %04X dropped (not wanted any more)\n", entry);
            std::fflush(stdout);
            if (done)
                done(0);
            return std::nullopt;
        }
        if (st->step == 0)
        {
            // A spawn record and group of our own (kSpawnPool) when one is
            // free: the room heap's are never given back, and a long fight's
            // copies (every wave's, on a client) ran it down.
            if (const uint32_t slot = freeSpawnSlot(env.rdram))
            {
                st->step = 2;
                result = slot + 0x40;
                st->unit = slot;
            }
        }
        switch (st->step++)
        {
        case 0:
            return kh2guest::Call{kAreaAlloc, {0x40u}, {}};
        case 1:
            st->unit = result;
            return kh2guest::Call{kAreaAlloc, {0x40u}, {}};
        case 2:
        {
            st->group = result;
            if (!st->unit || !st->group)
                break;
            std::memset(env.host(st->unit), 0, 0x40);
            std::memset(env.host(st->group), 0, 0x40);
            std::memcpy(env.host(st->unit), &entry, 4);
            std::memcpy(env.host(st->unit + 4), st->pos, 12);
            std::memcpy(env.host(st->unit + 0x14), &st->yaw, 4);
            if (serial >= 0)
            {
                // The room's own record of it, when there is one: what it is
                // made of besides its place (roomSpawnRecord).
                if (const uint32_t rec = roomSpawnRecord(env.rdram, entry, int16_t(serial)))
                {
                    std::memcpy(env.host(st->unit), env.host(rec), 0x40);
                    std::memcpy(env.host(st->unit + 4), st->pos, 12);
                    std::memcpy(env.host(st->unit + 0x14), &st->yaw, 4);
                    static std::set<uint32_t> told;
                    if (told.insert(entry).second)
                    {
                        std::printf("[puppets] %04X is made from the room's spawn record (%08X)\n", entry, rec);
                        std::fflush(stdout);
                    }
                }
                // The spawn entry's serial (UNIT_DATA_OBJ +0x1E), by which
                // the room's objects are told apart (enemies.cpp).
                const int16_t ser = int16_t(serial);
                std::memcpy(env.host(st->unit + 0x1E), &ser, 2);
            }
            // A player-class object (Sora's looks) is not made while our own
            // drive or revert is under way: both write our player's form data
            // and motion set names (asked again later).
            {
                uint32_t formTask = 0;
                std::memcpy(&formTask, env.host(0x00351184u), 4);
                const uint32_t rec = entryRecord(env.rdram, entry);
                if (formTask && rec && std::memcmp(env.host(rec + 8), "P_EX1", 5) == 0)
                {
                    std::printf("[puppets] making %04X waits: our drive or revert is under way\n", entry);
                    std::fflush(stdout);
                    break;
                }
            }
            const float p[4] = {st->pos[0], st->pos[1], st->pos[2], 1.0f};
            std::memcpy(env.host(env.scratch), p, 16);
            std::memcpy(&st->player, env.host(kh2state::addr::PlayerPtr), 4);
            for (int i = 0; i < 2; ++i)
                st->kept[i].assign(env.host(kKeptOnSpawn[i].first), env.host(kKeptOnSpawn[i].first) + kKeptOnSpawn[i].second);
            for (int i = 0; i < 3; ++i)
                st->globals[i].assign(env.host(kPlayerGlobals[i].first),
                                      env.host(kPlayerGlobals[i].first) + kPlayerGlobals[i].second);
            g_weaponFor.store(weapon, std::memory_order_relaxed); // (until this making is over)
            return kh2guest::Call{kObjFactory, {entry, env.scratch}, {st->yaw}};
        }
        case 3:
        {
            st->obj = result;
            // The factory made the new object GetPlayer()'s: give it back to
            // the player, if it was ours and the player is still there.
            uint32_t cur = 0;
            std::memcpy(&cur, env.host(kh2state::addr::PlayerPtr), 4);
            if (st->obj && cur == st->obj && st->player != st->obj)
            {
                bool live = false;
                for (const kh2state::ActorInfo &a : kh2state::actors(env.rdram))
                    live = live || a.address == st->player;
                if (live)
                    std::memcpy(env.host(kh2state::addr::PlayerPtr), &st->player, 4);
                else
                    std::fprintf(stderr, "[puppets] the player %08X went while spawning\n", st->player);
            }
            uint32_t vt = 0, setup = 0;
            if (st->obj)
                std::memcpy(&vt, env.host(st->obj), 4);
            if (vt >= 0x00100000u && vt < 0x02000000u)
                std::memcpy(&setup, env.host(vt + kVtableSetup), 4);
            if (setup)
                return kh2guest::Call{setup, {st->obj, st->group, st->unit}, {}};
            break;
        }
        default:
            break;
        }
        if (weapon)
            g_weaponFor.store(0, std::memory_order_relaxed);
        // What making it changed of our own player's (a drive form's
        // player-class object writes its form into "Sora's" sheet and his
        // motion set's name): back as it was. Not when our own drive or
        // revert started meanwhile (YS::CHANGEFORM's task, or our player is
        // another object now): what is there now is our new form's, and
        // putting the old back gave our form player the base motion set (a
        // stream of null calls, our main thread stuck).
        uint32_t formTask = 0, playerNow = 0;
        std::memcpy(&formTask, env.host(0x00351184u), 4);
        std::memcpy(&playerNow, env.host(kh2state::addr::PlayerPtr), 4);
        const bool ourDrive = formTask != 0 || (st->player && playerNow != st->player && playerNow != st->obj);
        const uint32_t made = entryRecord(env.rdram, entry);
        const bool soraLook = made && std::memcmp(env.host(made + 8), "P_EX1", 5) == 0;
        if (soraLook && st->obj && st->player && st->obj != st->player)
            for (int i = 0; i < 3; ++i)
            {
                const auto &[base, size] = kPlayerGlobals[i];
                if (st->globals[i].size() != size)
                    continue;
                for (uint32_t o = 0; o + 4 <= size; o += 4)
                {
                    uint32_t was = 0, now = 0;
                    std::memcpy(&was, st->globals[i].data() + o, 4);
                    std::memcpy(&now, env.host(base + o), 4);
                    {
                        static int diffs = 0;
                        if (was != now && now != 0 && (now & 3) == 0 && now >= 0x00100000u && now < 0x02000000u &&
                            diffs < 300 && std::getenv("KH2_SPAWN_DIFF"))
                        {
                            ++diffs;
                            std::printf("[puppets] making %04X: %08X %08X -> %08X\n", entry, base + o, was, now);
                        }
                    }
                    // (The player's own block at 0x01C5FFE0-0x01C60040, beside
                    // the player pointers 0x01C60018/0x01C60024: the objects
                    // that go with the player (its weapons, its motion's), set
                    // to the new object's. Our next drive took the avatar's:
                    // our form player's first frames called through nothing.)
                    if (base + o >= 0x01C5FFE0u && base + o < 0x01C60040u && was != now && now >= 0x01A00000u &&
                        now < 0x01C00000u && now != st->obj)
                    {
                        std::memcpy(env.host(base + o), &was, 4);
                        static int told = 0;
                        if (told++ < 40)
                        {
                            std::printf("[puppets] making %04X set the player's %08X (%08X -> %08X): back\n", entry,
                                        base + o, was, now);
                            std::fflush(stdout);
                        }
                        continue;
                    }
                    if (was == st->player && now == st->obj)
                    {
                        std::memcpy(env.host(base + o), &st->player, 4);
                        static int logged = 0;
                        if (logged++ < 40)
                        {
                            std::printf("[puppets] making %04X took the player pointer at %08X: back to %08X\n", entry,
                                        base + o, st->player);
                            std::fflush(stdout);
                        }
                    }
                }
            }
        for (int i = 0; i < 2 && !ourDrive; ++i)
            if (st->kept[i].size() == kKeptOnSpawn[i].second &&
                std::memcmp(env.host(kKeptOnSpawn[i].first), st->kept[i].data(), st->kept[i].size()) != 0)
            {
                std::printf("[puppets] making %04X changed our player's data at %08X: put back\n", entry,
                            kKeptOnSpawn[i].first);
                std::fflush(stdout);
                std::memcpy(env.host(kKeptOnSpawn[i].first), st->kept[i].data(), st->kept[i].size());
            }
        if (done)
            done(st->obj);
        return std::nullopt;
    });
}

void postLeave(uint32_t obj)
{
    kh2guest::post([obj](const kh2guest::Env &env, uint32_t, bool first) -> std::optional<kh2guest::Call> {
        if (!first)
            return std::nullopt;
        // Only while it is still in the object list: a room change may have
        // removed it since this was queued, and leaving twice frees it twice.
        bool live = false;
        for (const kh2state::ActorInfo &a : kh2state::actors(env.rdram))
            live = live || a.address == obj;
        if (!live)
            return std::nullopt;
        uint32_t vt = 0, fn = 0;
        std::memcpy(&vt, env.host(obj), 4);
        if (vt >= 0x00100000u && vt < 0x02000000u)
            std::memcpy(&fn, env.host(vt + kVtableLeave), 4);
        if (!fn)
            return std::nullopt;
        return kh2guest::Call{fn, {obj}, {}};
    });
}

// Puppets are NPC-class objects ("npc, no collision", objentry type 15) whose
// objentry record is dressed in the remote player's model and motion set
// names (the record's +0x08 and +0x28, 32 bytes each) before its files are
// requested and the object is made: the NPC class's code with the player's
// look and motions.
//
// The records are our own: the game looks entries up (Tz::JmInfo::
// GetCharaData, 0x0016E920 -> 0x001D3408) in up to three tables whose
// pointers are at 0x01D5BA10 (only the first, 00objentry.bin, is used), each
// "u32 3, u32 count, then sorted 0x60-byte records" searched by id. A third
// table at 0x01E4D000, in the gap the game never touches below the runtime's
// heap, holds two records copied from the townsfolk class's B_EX110_RTN
// (0x084C) with private ids, so no entry the game itself uses is changed.
constexpr uint32_t kPuppetEntries[kMaxPuppets] = {0x7F00, 0x7F01};
// The table's records: the spawn-mode puppets', then two for remote players'
// summons (summons.h), dressed the same way.
constexpr uint32_t kTableEntries = 4;
constexpr uint32_t kTableIds[kTableEntries] = {0x7F00, 0x7F01, 0x7F02, 0x7F03};
constexpr uint32_t kTemplateEntry = 0x084C; // B_EX110_RTN: type 15, "npc, no collision"
constexpr uint32_t kPrivateTable = 0x01E4D000u;
constexpr uint32_t kTableSlot = kh2state::addr::Obj0Ptr + 8; // the third table
constexpr uint32_t kEntrySize = 0x60, kEntryLook = 0x08, kEntryLookSize = 0x40;

uint32_t primaryRecord(const uint8_t *rdram, uint32_t id)
{
    uint32_t table, count;
    std::memcpy(&table, rdram + (kh2state::addr::Obj0Ptr & 0x01FFFFFFu), 4);
    if (!table || table >= 0x02000000u)
        return 0;
    std::memcpy(&count, rdram + ((table + 4) & 0x01FFFFFFu), 4);
    for (uint32_t i = 0; i < count && i < 4096; ++i)
    {
        const uint32_t rec = table + 8 + i * kEntrySize;
        uint32_t eid;
        std::memcpy(&eid, rdram + (rec & 0x01FFFFFFu), 4);
        if ((eid & 0xFFFF) == (id & 0xFFFF))
            return rec;
    }
    return 0;
}

// Our table in place and registered (any thread; idempotent). False until
// 00objentry.bin is loaded.
bool ensurePrivateTable(uint8_t *rdram)
{
    uint32_t slot;
    std::memcpy(&slot, rdram + kTableSlot, 4);
    if (slot && slot != kPrivateTable)
        return false; // someone else's (never seen)
    uint32_t head[2];
    std::memcpy(head, rdram + kPrivateTable, 8);
    if (slot == kPrivateTable && head[0] == 3 && head[1] == kTableEntries)
        return true;
    const uint32_t tmpl = primaryRecord(rdram, kTemplateEntry);
    if (!tmpl)
        return false;
    const uint32_t newHead[2] = {3, kTableEntries};
    std::memcpy(rdram + kPrivateTable, newHead, 8);
    for (uint32_t i = 0; i < kTableEntries; ++i)
    {
        uint8_t *rec = rdram + kPrivateTable + 8 + i * kEntrySize;
        std::memcpy(rec, rdram + (tmpl & 0x01FFFFFFu), kEntrySize);
        std::memcpy(rec, &kTableIds[i], 4);
    }
    const uint32_t table = kPrivateTable;
    std::memcpy(rdram + kTableSlot, &table, 4);
    return true;
}

uint32_t entryRecord(const uint8_t *rdram, uint32_t id)
{
    for (uint32_t i = 0; i < kTableEntries; ++i)
        if ((id & 0xFFFF) == kTableIds[i])
            return ensurePrivateTable(const_cast<uint8_t *>(rdram)) ? kPrivateTable + 8 + i * kEntrySize : 0;
    return primaryRecord(rdram, id);
}

struct Dress
{
    bool saved = false;
    uint8_t original[kEntryLookSize];
};
Dress g_dress[kTableEntries]; // EE thread only (guest jobs)

int dressSlot(uint32_t puppetEntry)
{
    for (size_t i = 0; i < kTableEntries; ++i)
        if (kTableIds[i] == puppetEntry)
            return int(i);
    return -1;
}

// Guest job: give `puppetEntry` the look of `lookEntry` (0: its own again).
void postDress(uint32_t puppetEntry, uint32_t lookEntry)
{
    kh2guest::post([puppetEntry, lookEntry](const kh2guest::Env &env, uint32_t, bool) -> std::optional<kh2guest::Call> {
        const int slot = dressSlot(puppetEntry);
        const uint32_t rec = entryRecord(env.rdram, puppetEntry);
        if (slot < 0 || !rec)
            return std::nullopt;
        Dress &d = g_dress[slot];
        uint8_t *look = env.host(rec + kEntryLook);
        if (!lookEntry)
        {
            if (d.saved)
                std::memcpy(look, d.original, kEntryLookSize);
            d.saved = false;
            return std::nullopt;
        }
        const uint32_t from = entryRecord(env.rdram, lookEntry);
        if (!from)
        {
            std::printf("[puppets] no objentry %04X to dress %04X as\n", lookEntry, puppetEntry);
            return std::nullopt;
        }
        if (!d.saved)
        {
            std::memcpy(d.original, look, kEntryLookSize);
            d.saved = true;
        }
        std::memcpy(look, env.host(from + kEntryLook), kEntryLookSize);
        std::printf("[puppets] entry %04X dressed as %.32s\n", puppetEntry, reinterpret_cast<const char *>(look));
        std::fflush(stdout);
        return std::nullopt;
    });
}

void writeTransform(uint8_t *rdram, uint32_t obj, const float pos[3], float yaw)
{
    float p[4] = {pos[0], pos[1], pos[2], 1.0f};
    float d[4] = {std::sin(yaw), 0.0f, std::cos(yaw), yaw};
    std::memcpy(rdram + ((obj + kh2state::addr::ObjPos) & 0x01FFFFFFu), p, sizeof(p));
    std::memcpy(rdram + ((obj + kh2state::addr::ObjDir) & 0x01FFFFFFu), d, sizeof(d));
}

// Our puppets' motions are ours: the NPC class's own code (its stand-still
// handler while its action is off, its routine otherwise) starts its idle
// motion every frame, so the puppet glided along standing. While a puppet
// follows a player, YS::MOTION::change / start_num on its MOTION start only
// the motion the player is playing.
struct Guard
{
    std::atomic<uint32_t> motion{0}; // puppet object + 0x140; 0: none
    std::atomic<int32_t> wanted{-1};
};
// Our puppets, then the party members players stand in for (2), then avatars
// (2), then remote players' summons (2).
constexpr size_t kGuards = kMaxPuppets + 6;
Guard g_guards[kGuards];
float g_lastMotionTime[kGuards] = {};
uint64_t g_lastStepFrame[kGuards] = {}; // guest frame of the last look at it
PS2Runtime::RecompiledFunction g_motionUpdate = nullptr;
constexpr uint32_t kMotionUpdate = 0x0017F620; // YS::MOTION's per-frame step (MOTION*, float dt)
constexpr uint32_t kFrameDelta = 0x00349E10;   // the dt YS::OBJ's update passes it

// An object we drive has its action off (0x200000 at +0x10C), and for the
// classes we use that also stops its motion's per-frame step: the player's
// run was started on it but stood still (they glided along). If its
// motion's time did not move since the last frame, step it here, as the
// object's own update would. Once a frame: the matrix is built more than
// once a frame for some (party members), and the second look saw no change
// since the first and stepped it again after the game's own step, so
// stand-ins played every motion at twice the speed.
void stepFrozenMotion(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t obj)
{
    if (!g_motionUpdate)
        return;
    const uint32_t m = obj + kh2state::addr::ObjMotion;
    for (size_t i = 0; i < kGuards; ++i)
    {
        if (i == kMaxPuppets + 2 || i == kMaxPuppets + 3)
            continue; // (avatars: player objects step their own)
        if (g_guards[i].motion.load(std::memory_order_relaxed) != m)
            continue;
        const uint64_t frame = ps2PadCurrentGuestFrame();
        if (frame == g_lastStepFrame[i])
            return;
        g_lastStepFrame[i] = frame;
        uint32_t flags = 0;
        std::memcpy(&flags, rdram + ((obj + 0x10C) & 0x01FFFFFFu), 4);
        float t = 0;
        std::memcpy(&t, rdram + ((m + 0x30) & 0x01FFFFFFu), 4);
        const bool frozen = (flags & 0x200000u) && t == g_lastMotionTime[i];
        if (frozen)
        {
            float dt = 1.0f;
            std::memcpy(&dt, rdram + kFrameDelta, 4);
            if (!(dt > 0.0f && dt < 10.0f))
                dt = 1.0f;
            // Only the clock: the whole step (0x17F620) also works through
            // a queue of motions these objects never filled and started
            // stale entries every frame (run, idle, run, ...).
            float speed = 1.0f;
            std::memcpy(&speed, rdram + ((m + 0xF4) & 0x01FFFFFFu), 4);
            if (!(speed > 0.0f && speed < 10.0f))
                speed = 1.0f;
            const float next = t + dt * speed;
            std::memcpy(rdram + ((m + 0x30) & 0x01FFFFFFu), &next, 4);
            (void)runtime;
            (void)ctx;
            float after = 0;
            std::memcpy(&after, rdram + ((m + 0x30) & 0x01FFFFFFu), 4);
            static int logged = 0;
            if (logged < 40 && std::getenv("KH2_MOTION_LOG"))
            {
                ++logged;
                std::printf("[motion] stepped %08X: %.2f -> %.2f (dt %.2f)\n", obj, t, after, dt);
                std::fflush(stdout);
            }
            t = after;
        }
        g_lastMotionTime[i] = t;
        return;
    }
}
PS2Runtime::RecompiledFunction g_change = nullptr, g_startNum = nullptr, g_push = nullptr, g_start = nullptr,
                               g_startQueued = nullptr, g_locomotion = nullptr;

bool blocked(const uint8_t *rdram, R5900Context *ctx, const char *what)
{
    const uint32_t m = getRegU32(ctx, 4);
    const int32_t id = static_cast<int32_t>(getRegU32(ctx, 5));
    for (const Guard &g : g_guards)
        if (m && g.motion.load(std::memory_order_relaxed) == m)
        {
            // Only an object we drive (its action off): a new object made at
            // the address of one we drove has to start its motions itself.
            uint32_t flags = 0;
            std::memcpy(&flags, rdram + ((m - kh2state::addr::ObjMotion + 0x10C) & 0x01FFFFFFu), 4);
            if (!(flags & 0x200000u))
                return false;
            const int32_t want = g.wanted.load(std::memory_order_relaxed);
            static int traced = 0;
            if (std::getenv("KH2_MOTION_LOG") && traced < 3000)
            {
                ++traced;
                std::printf("[motion] %s(%d) on %08X from %08X (want %d)\n", what, id, m - kh2state::addr::ObjMotion,
                            getRegU32(ctx, 31), want);
                std::fflush(stdout);
            }
            if (want < 0 || id == want)
                return false;
            static int logged = 0;
            if (std::getenv("KH2_PUPPET_LOG") && logged < 20)
            {
                ++logged;
                std::printf("[puppets] kept %s(%d) off puppet motion %08X (want %d, from %08X)\n", what, id, m, want,
                            getRegU32(ctx, 31));
                std::fflush(stdout);
            }
            setReturnU32(ctx, 0);
            ctx->pc = getRegU32(ctx, 31);
            return true;
        }
    return false;
}
void changeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (!blocked(rdram, ctx, "change"))
        kh2::callOriginal(g_change, rdram, ctx, runtime);
}
// YS::MOTION::push(id, blend, start, callback): queues a motion the
// per-frame step starts later (a party member's own routine queues its idle).
void pushHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (!blocked(rdram, ctx, "push"))
        kh2::callOriginal(g_push, rdram, ctx, runtime);
}
// FUN_0017F488(MOTION*, id, f12, f13): the direct motion start the player
// and party classes' own code use (run when moving, idle when not).
void startHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (!blocked(rdram, ctx, "start"))
        kh2::callOriginal(g_start, rdram, ctx, runtime);
}
// FUN_0017F268(MOTION*, id, f12, f13): the start the per-frame step (0x17F620)
// calls for each queued motion. change() and start() reach it with a direct
// jump, so this only sees the queue: a driven object's own routine queues
// its idle there, and it undid the run we set (index 2 -> 0 every frame).
void startQueuedHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (!blocked(rdram, ctx, "queued"))
        kh2::callOriginal(g_startQueued, rdram, ctx, runtime);
}
// FUN_0017C160(controller, OBJ*): the walk controller's per-frame step (its
// vtable +0x18, from the object update at 0x16AB54). It picks idle, walk or
// run from the object's own velocity (+0x110/+0x114) and changes the motion
// with a direct jump that no hook above sees. We move driven objects by
// position, so their velocity stays 0 and it put them back to idle every
// frame (index 2 -> 0: the stand-ins glided). Skip it for those.
void locomotionHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t obj = getRegU32(ctx, 5);
    const uint32_t m = obj + kh2state::addr::ObjMotion;
    if (obj)
        for (const Guard &g : g_guards)
            if (g.motion.load(std::memory_order_relaxed) == m)
            {
                uint32_t flags = 0;
                std::memcpy(&flags, rdram + ((obj + 0x10C) & 0x01FFFFFFu), 4);
                if ((flags & 0x200000u) && g.wanted.load(std::memory_order_relaxed) >= 0)
                {
                    ctx->pc = getRegU32(ctx, 31);
                    return;
                }
                break;
            }
    kh2::callOriginal(g_locomotion, rdram, ctx, runtime);
}
void startNumHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (!blocked(rdram, ctx, "start_num"))
        kh2::callOriginal(g_startNum, rdram, ctx, runtime);
}

// FUN_001B99D0: each frame the game works out the motion of the objects on
// its list (head 0x01D48DB0, next at +0x8B8), a held object (its owner at
// +0x570) only once its owner's is done (the owner's +0x7F8 & 0x100), and it
// goes round the list until it is empty. An owner that is not on the list is
// never done: a copy of ours kept aside (not acted, see kNoAct) with its
// Keyblade in hand stopped the game there for good, inside one frame (the
// picture frozen, the music going on: a friend driving in a fight). What is
// held by an object that is not on the list does not wait for it.
constexpr uint32_t kCalcMotions = 0x001B99D0, kCalcList = 0x01D48DB0, kCalcNext = 0x8B8, kObjHolder = 0x570,
                   kObjState = 0x7F8;
PS2Runtime::RecompiledFunction g_calcMotions = nullptr;
// (KH2_UPDATE_LOG=1: which objects the game updates, FUN_001B9420(obj), and what its "may it be destroyed" says.)
PS2Runtime::RecompiledFunction g_objUpdate = nullptr;
std::map<uint32_t, int> g_updates; // EE thread
void objUpdateHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == 0x001B9420u)
    {
        const uint32_t o = getRegU32(ctx, 4);
        ++g_updates[o];
        static int frames = 0;
        uint32_t player;
        std::memcpy(&player, rdram + kh2state::addr::PlayerPtr, 4);
        if (o == player && ++frames % 300 == 0)
        {
            std::printf("[update] in 300 frames:");
            for (uint32_t a = 0, x = 0, n = 0; n < 60; ++n)
            {
                std::memcpy(&x, rdram + (a ? ((a + 0x8B4) & 0x01FFFFFFu) : 0x01D48DA0u), 4);
                if (!x)
                    break;
                a = x;
                uint32_t f108 = 0;
                std::memcpy(&f108, rdram + ((a + 0x108) & 0x01FFFFFFu), 4);
                std::printf(" %08X:%d%s", a, g_updates[a], (f108 & 0x10000000u) ? "(going)" : "");
            }
            std::printf("\n");
            std::fflush(stdout);
            g_updates.clear();
        }
    }
    kh2::callOriginal(g_objUpdate, rdram, ctx, runtime);
}
// (KH2_ATTACK_LOG=1: an attack's two objects (+8, +0x10) are counted on as it is made (their +0x488) and counted off as
// it ends; an attack whose objects changed in between leaves one object counted on for good.)
constexpr uint32_t kAttackMake[] = {0x0018D050u, 0x0018D238u}, kAttackEnd[] = {0x0018D420u, 0x0018D500u, 0x0018D590u};
PS2Runtime::RecompiledFunction g_attackMake[2] = {}, g_attackEnd[3] = {};
std::map<uint32_t, std::pair<uint32_t, uint32_t>> g_attacks; // EE thread
template <size_t N> void attackMakeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kAttackMake[N])
    {
        if (g_attacks.size() > 4096)
            g_attacks.clear();
        g_attacks[getRegU32(ctx, 4)] = {getRegU32(ctx, 5), getRegU32(ctx, 6)};
    }
    kh2::callOriginal(g_attackMake[N], rdram, ctx, runtime);
}
template <size_t N> void attackEndHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kAttackEnd[N])
    {
        const uint32_t rec = getRegU32(ctx, 4);
        uint32_t now[2] = {};
        std::memcpy(&now[0], rdram + ((rec + 8) & 0x01FFFFFFu), 4);
        std::memcpy(&now[1], rdram + ((rec + 0x10) & 0x01FFFFFFu), 4);
        const auto it = g_attacks.find(rec);
        static int told = 0;
        if (it == g_attacks.end())
        {
            if (told++ < 40)
                std::printf("[attack] %08X ends (%08X, %08X; from %08X) and was not seen being made\n", rec, now[0], now[1],
                            getRegU32(ctx, 31));
        }
        else
        {
            if ((it->second.first != now[0] || it->second.second != now[1]) && told++ < 40)
                std::printf("[attack] %08X was made for %08X, %08X and ends for %08X, %08X (from %08X)\n", rec, it->second.first,
                            it->second.second, now[0], now[1], getRegU32(ctx, 31));
            g_attacks.erase(it);
        }
        std::fflush(stdout);
    }
    kh2::callOriginal(g_attackEnd[N], rdram, ctx, runtime);
}
std::atomic<int64_t> g_lastWalkMs{0};
int64_t wallMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
void calcMotionsHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kCalcMotions)
    {
        g_lastWalkMs.store(wallMs(), std::memory_order_relaxed);
        const auto word = [&](uint32_t a) {
            uint32_t v;
            std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4);
            return v;
        };
        const auto ok = [](uint32_t a) { return a >= 0x00100000u && a < 0x02000000u && !(a & 3); };
        // (And what is held by an object that is no longer among the game's
        // objects at all lets go of it: the game's update goes round its
        // objects until each held one's holder is done (FUN_001B9670), for
        // good when the holder is gone.)
        {
            static uint32_t objects[512];
            int count = 0;
            for (uint32_t o = word(0x01D48DA0u); ok(o) && count < 512; o = word(o + 0x8B4))
                objects[count++] = o;
            // (An object that is going is destroyed only once its list of
            // effects is empty (FUN_00198510: its model at +0x80 and the list's
            // head at +0x8C both set: not yet; an effect leaves the list when
            // it is over, FUN_001DE610) and nothing counts on it any more
            // (+0x488: its script threads and attacks). Our form change waits
            // for our old player to be gone. Still going a second later: said
            // once, with what holds it.)
            {
                static std::map<uint32_t, int> waits; // going object -> walks seen
                if (waits.size() > 64)
                    waits.clear();
                for (int i = 0; i < count; ++i)
                {
                    const uint32_t o = objects[i];
                    if (!(word(o + 0x108) & 0x10000000u))
                    {
                        waits.erase(o);
                        continue;
                    }
                    if (++waits[o] != 120) // (the walk runs twice a frame)
                        continue;
                    const uint32_t inst = word(o + 0x8C), rec = word(o + 0x8);
                    std::printf("[puppets] %08X (entry %04X) is still going after a second: counted on by %d; its first effect %08X "
                                "(object %08X, flags %08X)\n",
                                o, ok(rec) ? word(rec) & 0xFFFF : 0, int(word(o + 0x488)), inst, ok(inst) ? word(inst + 0x48) : 0,
                                ok(inst) && ok(word(inst + 0x40)) ? word(word(inst + 0x40) + 8) : 0);
                    std::fflush(stdout);
                }
            }
            for (int i = 0; i < count && count < 512; ++i)
            {
                const uint32_t holder = word(objects[i] + kObjHolder);
                if (!holder)
                    continue;
                bool there = false;
                for (int k = 0; k < count && !there; ++k)
                    there = objects[k] == holder;
                if (there)
                    continue;
                const uint32_t zero = 0, pose = word(objects[i] + 0x80C);
                std::memcpy(rdram + ((objects[i] + 0x60C) & 0x01FFFFFFu), &pose, 4); // (as YS::OBJ::detach)
                std::memcpy(rdram + ((objects[i] + kObjHolder) & 0x01FFFFFFu), &zero, 4);
                static int told = 0;
                if (told++ < 20)
                {
                    std::printf("[puppets] %08X is held by %08X, which is not among the objects any more: it lets go\n",
                                objects[i], holder);
                    std::fflush(stdout);
                }
            }
        }
        uint32_t listed[256];
        int n = 0;
        for (uint32_t o = word(kCalcList); ok(o) && n < 256; o = word(o + kCalcNext))
            listed[n++] = o;
        for (int i = 0; i < n; ++i)
        {
            const uint32_t holder = word(listed[i] + kObjHolder);
            if (!ok(holder) || (word(holder + kObjState) & 0x100u))
                continue;
            bool on = false;
            for (int k = 0; k < n && !on; ++k)
                on = listed[k] == holder;
            if (on)
                continue;
            const uint32_t state = word(holder + kObjState) | 0x100u;
            std::memcpy(rdram + ((holder + kObjState) & 0x01FFFFFFu), &state, 4);
            static int told = 0;
            if (told++ < 10)
            {
                std::printf("[puppets] %08X is held by %08X, whose motion is not worked out this frame: it does not wait\n",
                            listed[i], holder);
                std::fflush(stdout);
            }
        }
    }
    kh2::callOriginal(g_calcMotions, rdram, ctx, runtime);
}

// FUN_00320468(list, obj): takes obj off a list (next at +0x8B8), looking for
// it from the head on and never stopping when it is not there (past the last
// one it reads on from address 0). The motion walk above takes off each
// object it has worked out; one that is not on the list stopped the game
// there for good. Not on the list: nothing to take off.
constexpr uint32_t kListRemove = 0x00320468;
PS2Runtime::RecompiledFunction g_listRemove = nullptr;
void listRemoveHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kListRemove)
    {
        const auto word = [&](uint32_t a) {
            uint32_t v;
            std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4);
            return v;
        };
        const auto ok = [](uint32_t a) { return a >= 0x00100000u && a < 0x02000000u && !(a & 3); };
        const uint32_t list = getRegU32(ctx, 4), obj = getRegU32(ctx, 5);
        bool on = false;
        int n = 0;
        if (ok(list))
            for (uint32_t o = word(list); ok(o) && n < 4096 && !on; o = word(o + kCalcNext), ++n)
                on = o == obj;
        if (ok(list) && !on)
        {
            static int told = 0;
            if (told++ < 20)
            {
                std::printf("[puppets] %08X is taken off the motion list, and is not on it (%d there; flags %08X state %08X "
                            "holder %08X; walk s0 %08X s1 %08X s2 %08X ra %08X): left alone\n",
                            obj, n, ok(obj) ? word(obj + 0x10C) : 0, ok(obj) ? word(obj + kObjState) : 0,
                            ok(obj) ? word(obj + kObjHolder) : 0, getRegU32(ctx, 16), getRegU32(ctx, 17), getRegU32(ctx, 18),
                            getRegU32(ctx, 31));
                std::fflush(stdout);
            }
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
    }
    kh2::callOriginal(g_listRemove, rdram, ctx, runtime);
}

// FUN_00193608(obj) override; runs on the EE thread.
void buildMatrixHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    {
        // Once a frame, at the player: run queued guest-side jobs.
        uint32_t player;
        std::memcpy(&player, rdram + kh2state::addr::PlayerPtr, 4);
        // (A job part way goes on at the object it started at, whatever the
        // player pointer says by then: a player-class object's leave clears
        // the game's player pointers, ours too, and the step that puts them
        // back is the job's next one. Waiting for the pointer, that step
        // never came: our player was "gone" for good, with its HUD, and no
        // job ran again: a player's avatar made again in a fight.)
        static uint32_t jobAt = 0;
        const uint32_t at = getRegU32(ctx, 4);
        if ((player && at == player) || (at && at == jobAt && kh2guest::busy()))
        {
            jobAt = at;
            kh2guest::runPending(rdram, ctx, runtime, kh2state::addr::ObjBuildMatrix); // may not return
        }
    }
    if (g_objUpdate && ctx->pc == kh2state::addr::ObjBuildMatrix)
    {
        // (KH2_UPDATE_LOG: who works out the matrices of an object that is going)
        const uint32_t o = getRegU32(ctx, 4);
        uint32_t f108 = 0;
        if (o >= 0x00100000u && o < 0x02000000u)
            std::memcpy(&f108, rdram + ((o + 0x108) & 0x01FFFFFFu), 4);
        static std::map<uint64_t, int> seen;
        if ((f108 & 0x10000000u) && seen.size() < 64 && seen[(uint64_t(o) << 32) | getRegU32(ctx, 31)]++ == 0)
        {
            std::printf("[update] matrices of %08X, which is going, asked from %08X (s0 %08X s1 %08X)\n", o, getRegU32(ctx, 31),
                        getRegU32(ctx, 16), getRegU32(ctx, 17));
            std::fflush(stdout);
        }
    }
    stepFrozenMotion(rdram, ctx, runtime, getRegU32(ctx, 4));
    if (g_any.load(std::memory_order_relaxed) || g_anyOverride.load(std::memory_order_relaxed))
    {
        const uint32_t obj = getRegU32(ctx, 4);
        std::lock_guard<std::mutex> lock(g_mutex);
        bool done = false;
        for (const Slot &s : g_slots)
            if (s.active && !s.pending && s.object == obj)
            {
                writeTransform(rdram, obj, s.pos, s.yaw);
                done = true;
                break;
            }
        for (const auto &list : g_overrides)
        {
            if (done)
                break;
            for (const Override &o : list)
                if (o.object == obj)
                {
                    writeTransform(rdram, obj, o.pos, o.yaw);
                    done = true;
                    break;
                }
        }
    }
    kh2::callOriginal(g_buildMatrix, rdram, ctx, runtime);
}

bool usable(const kh2state::ActorInfo &a)
{
    // Townsfolk and named NPCs; not the player, weapons, prizes or enemies.
    return a.type == 2 || a.type == 15 || a.type == 8;
}
// FUN_0011D6C0(model, bone, out): a model's bone matrix. A weapon asks its
// holder's model for the hand bone every frame; a stand-in made in a drive
// form's look has no model until the look has loaded (+0x670 is null for a
// few frames), and the game then calls through a null table. Give it a
// plain matrix until the model is there: the weapon sits at the holder.
// FUN_0017EFA0(MOTION*, motion file, f12, f13): starts a motion from its
// file, whose first animation part (BAR type 9) it plays without looking:
// a file that has none (a drive form's motion on a stand-in made in that
// form, whose motions are not all loaded) left it calling through 0. Such a
// motion is not started; the current one goes on.
// FUN_00185A68(obj, kind, arg): a motion's cue, handed to the object at
// obj+0x9F4 through its vtable +0x50. A stand-in (a party member) playing
// Sora's victory motion met a cue meant for the player: its +0x9F4 is the
// player, whose class has nothing there, and the game called 0. Such a cue
// is dropped.
constexpr uint32_t kMotionCue = 0x00185A68;
PS2Runtime::RecompiledFunction g_motionCue = nullptr;

void motionCueHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t obj = getRegU32(ctx, 4);
    uint32_t to = 0, vt = 0, fn = 0;
    auto rd32 = [&](uint32_t a) {
        uint32_t v = 0;
        if (a >= 0x00100000u && a < 0x02000000u - 4)
            std::memcpy(&v, rdram + a, 4);
        return v;
    };
    to = rd32(obj + 0x9F4);
    vt = to ? rd32(to) : 0;
    fn = vt ? rd32(vt + 0x50) : 0;
    if (ctx->pc == kMotionCue && !fn)
    {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 8)
        {
            std::printf("[puppets] motion cue %u on %08X has nobody to take it (%08X): dropped\n", getRegU32(ctx, 5),
                        obj, to);
            std::fflush(stdout);
        }
        setReturnU32(ctx, 0);
        ctx->pc = getRegU32(ctx, 31);
        return;
    }
    kh2::callOriginal(g_motionCue, rdram, ctx, runtime);
}

constexpr uint32_t kMotionSet = 0x0017EFA0;
PS2Runtime::RecompiledFunction g_motionSet = nullptr;

void motionSetHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t file = getRegU32(ctx, 5);
    if (ctx->pc == kMotionSet && file >= 0x00100000u && file < 0x02000000u - 0x10)
    {
        uint32_t count = 0;
        std::memcpy(&count, rdram + file + 4, 4);
        bool anim = false, ready = false;
        auto inRam = [](uint32_t x) { return x >= 0x00100000u && x < 0x02000000u - 0x10; };
        for (uint32_t i = 0; i < count && i < 256 && !anim; ++i)
        {
            uint16_t type = 0;
            const uint32_t at = file + 0x10 + i * 0x10;
            if (at + 0x10 > 0x02000000u)
                break;
            std::memcpy(&type, rdram + at, 2);
            anim = type == 9;
            if (anim)
            {
                // The animation's object (the entry's +8, once the file is
                // set up) and its vtable's +8, which the motion set calls: a
                // file still being read has neither (a crash at 0x0017F090).
                uint32_t data = 0, vt = 0, fn = 0;
                std::memcpy(&data, rdram + at + 8, 4);
                if (inRam(data))
                    std::memcpy(&vt, rdram + data, 4);
                if (inRam(vt))
                    std::memcpy(&fn, rdram + vt + 8, 4);
                ready = inRam(fn);
            }
        }
        if (anim && !ready)
        {
            static std::atomic<int> loggedNotReady{0};
            if (loggedNotReady.fetch_add(1) < 8)
            {
                std::printf("[puppets] motion file %08X on %08X is not set up yet: not started\n", file,
                            getRegU32(ctx, 4));
                std::fflush(stdout);
            }
            setReturnU32(ctx, 0);
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        if (!anim)
        {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1) < 8)
            {
                std::printf("[puppets] motion file %08X on %08X has no animation (not loaded): not started\n", file,
                            getRegU32(ctx, 4));
                std::fflush(stdout);
            }
            setReturnU32(ctx, 0);
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
    }
    kh2::callOriginal(g_motionSet, rdram, ctx, runtime);
}

constexpr uint32_t kBoneMatrix = 0x0011D6C0;
PS2Runtime::RecompiledFunction g_boneMatrix = nullptr;
std::atomic<uint32_t> g_boneMisses{0};

void boneMatrixHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t model = getRegU32(ctx, 4);
    uint32_t inner = 0;
    if (model && model < 0x02000000u)
        std::memcpy(&inner, rdram + model + 0x14, 4);
    if (inner || ctx->pc != kBoneMatrix) // (or going on with a paused call)
    {
        kh2::callOriginal(g_boneMatrix, rdram, ctx, runtime);
        return;
    }
    const uint32_t out = getRegU32(ctx, 6);
    if (out && out < 0x02000000u - 64)
    {
        const float id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        std::memcpy(rdram + out, id, sizeof(id));
    }
    ctx->f[0] = 0.0f;
    setReturnU32(ctx, out);
    if (g_boneMisses.fetch_add(1) < 4)
    {
        std::printf("[puppets] bone %u asked of a model that is not loaded yet (0x%08X): a plain matrix given\n",
                    getRegU32(ctx, 5), model);
        std::fflush(stdout);
    }
}
} // namespace

bool install(PS2Runtime &runtime)
{
    g_motionCue = runtime.lookupFunction(kMotionCue);
    if (!g_motionCue || !runtime.replaceFunction(kMotionCue, &motionCueHook))
        g_motionCue = nullptr;
    g_motionSet = runtime.lookupFunction(kMotionSet);
    if (!g_motionSet || !runtime.replaceFunction(kMotionSet, &motionSetHook))
        g_motionSet = nullptr;
    g_boneMatrix = runtime.lookupFunction(kBoneMatrix);
    if (!g_boneMatrix || !runtime.replaceFunction(kBoneMatrix, &boneMatrixHook))
        g_boneMatrix = nullptr;
    if (std::getenv("KH2_ATTACK_LOG"))
    {
        static const PS2Runtime::RecompiledFunction makes[] = {&attackMakeHook<0>, &attackMakeHook<1>};
        static const PS2Runtime::RecompiledFunction ends[] = {&attackEndHook<0>, &attackEndHook<1>, &attackEndHook<2>};
        for (size_t i = 0; i < 2; ++i)
            if ((g_attackMake[i] = runtime.lookupFunction(kAttackMake[i])))
                runtime.replaceFunction(kAttackMake[i], makes[i]);
        for (size_t i = 0; i < 3; ++i)
            if ((g_attackEnd[i] = runtime.lookupFunction(kAttackEnd[i])))
                runtime.replaceFunction(kAttackEnd[i], ends[i]);
    }
    if (std::getenv("KH2_UPDATE_LOG"))
    {
        g_objUpdate = runtime.lookupFunction(0x001B9420u);
        if (g_objUpdate)
            runtime.replaceFunction(0x001B9420u, &objUpdateHook);
    }
    g_listRemove = runtime.lookupFunction(kListRemove);
    g_getWeaponEntry = runtime.lookupFunction(kGetWeaponEntry);
    if (!g_getWeaponEntry || !runtime.replaceFunction(kGetWeaponEntry, &weaponEntryHook))
    {
        std::fprintf(stderr, "[puppets] could not hook 0x%08X: avatars hold our Keyblade\n", kGetWeaponEntry);
        g_getWeaponEntry = nullptr;
    }
    if (!g_listRemove || !runtime.replaceFunction(kListRemove, &listRemoveHook))
    {
        std::fprintf(stderr, "[puppets] could not hook 0x%08X\n", kListRemove);
        g_listRemove = nullptr;
    }
    g_calcMotions = runtime.lookupFunction(kCalcMotions);
    if (!g_calcMotions || !runtime.replaceFunction(kCalcMotions, &calcMotionsHook))
    {
        std::fprintf(stderr, "[puppets] could not hook 0x%08X\n", kCalcMotions);
        g_calcMotions = nullptr;
    }
    g_buildMatrix = runtime.lookupFunction(kh2state::addr::ObjBuildMatrix);
    if (!g_buildMatrix || !runtime.replaceFunction(kh2state::addr::ObjBuildMatrix, &buildMatrixHook))
    {
        std::fprintf(stderr, "[puppets] could not hook 0x%08X\n", kh2state::addr::ObjBuildMatrix);
        g_buildMatrix = nullptr;
        return false;
    }
    constexpr uint32_t kStartNum = 0x0017EDA8; // YS::MOTION::start_num(int, float, float)
    g_motionUpdate = runtime.lookupFunction(kMotionUpdate);
    g_change = runtime.lookupFunction(kMotionChange);
    g_startNum = runtime.lookupFunction(kStartNum);
    if (!g_change || !runtime.replaceFunction(kMotionChange, &changeHook))
        g_change = nullptr;
    // Not start_num: it takes a motion set's entry number, which change()
    // itself passes on (run, motion 2, is entry 8 for Roxas): guarding it by
    // motion id stopped our own changes half way (the stand-ins glided).
    (void)kStartNum;
    constexpr uint32_t kMotionStart = 0x0017F488;
    g_start = runtime.lookupFunction(kMotionStart);
    if (!g_start || !runtime.replaceFunction(kMotionStart, &startHook))
        g_start = nullptr;
    constexpr uint32_t kMotionPush = 0x0017F5E0;
    g_push = runtime.lookupFunction(kMotionPush);
    if (!g_push || !runtime.replaceFunction(kMotionPush, &pushHook))
        g_push = nullptr;
    constexpr uint32_t kMotionStartQueued = 0x0017F268;
    g_startQueued = runtime.lookupFunction(kMotionStartQueued);
    if (!g_startQueued || !runtime.replaceFunction(kMotionStartQueued, &startQueuedHook))
        g_startQueued = nullptr;
    constexpr uint32_t kLocomotion = 0x0017C160;
    g_locomotion = runtime.lookupFunction(kLocomotion);
    if (!g_locomotion || !runtime.replaceFunction(kLocomotion, &locomotionHook))
        g_locomotion = nullptr;
    (void)&startNumHook;
    g_startNum = nullptr;
    return true;
}

void setEnabled(bool on) { g_enabled = on; }
void requestSpawn(uint32_t entryId, float distance)
{
    // Read where the player is when the job starts, then spawn there.
    kh2guest::post([entryId, distance](const kh2guest::Env &env, uint32_t, bool) -> std::optional<kh2guest::Call> {
        uint32_t player;
        std::memcpy(&player, env.host(kh2state::addr::PlayerPtr), 4);
        if (player)
        {
            float pos[4], dir[4];
            std::memcpy(pos, env.host(player + kh2state::addr::ObjPos), 16);
            std::memcpy(dir, env.host(player + kh2state::addr::ObjDir), 16);
            pos[0] += dir[0] * distance;
            pos[2] += dir[2] * distance;
            const float where[3] = {pos[0], pos[1], pos[2]};
            postSpawn(entryId, where, dir[3], [entryId, where](uint32_t obj) {
                std::printf("[puppets] spawned entry %04X at %.0f,%.0f,%.0f -> object %08X\n", entryId, where[0],
                            where[1], where[2], obj);
                std::fflush(stdout);
            });
        }
        return std::nullopt;
    });
}
bool enabled() { return g_enabled; }

void update(const uint8_t *rdram, const std::vector<Target> &targets)
{
    if (!g_buildMatrix)
        return;
    const kh2state::State st = kh2state::read(rdram);
    std::vector<kh2state::ActorInfo> actors;
    auto haveActors = [&]() -> const std::vector<kh2state::ActorInfo> & {
        if (actors.empty())
            actors = kh2state::actors(rdram);
        return actors;
    };
    const double t = now();
    std::lock_guard<std::mutex> lock(g_mutex);
    bool any = false;
    for (Slot &s : g_slots)
    {
        if (!s.active)
            continue;
        // Still wanted? Same player, in our room, and the object still exists.
        const Target *tg = nullptr;
        for (const Target &x : targets)
            if (x.playerId == s.playerId)
                tg = &x;
        const bool sameRoom = tg && tg->world == st.now.world && tg->room == st.now.room;
        bool keep = g_enabled && sameRoom;
        if (keep && !s.pending)
        {
            keep = false;
            for (const kh2state::ActorInfo &a : haveActors())
                keep = keep || a.address == s.object;
        }
        if (!keep)
        {
            std::printf("[puppets] player %u releases %s\n", s.playerId + 1, s.name);
            std::fflush(stdout);
            bool there = false;
            if (s.spawned && s.object && (sameRoom || !tg))
                for (const kh2state::ActorInfo &a : haveActors())
                    there = there || a.address == s.object;
            if (there)
            {
                // Ours and still in the object list: make it leave. (The
                // record keeps their look; the entry is ours alone.)
                postLeave(s.object);
            }
            s = Slot{};
            continue;
        }
        any = true;
        std::memcpy(s.pos, tg->pos, sizeof(s.pos));
        s.yaw = tg->yaw;
        if (s.pending)
        {
            // Spawn once its files have had time to load (the request is
            // asynchronous; 1.5 s is plenty for a model and its motions).
            // One spawn at a time, and only in free play (not during a
            // cutscene, when jobs wait and the room may change under them).
            bool another = false;
            for (const Slot &o : g_slots)
                another = another || (&o != &s && o.active && o.pending && o.spawnPosted);
            if (!s.spawnPosted && s.loadRequested && t - s.loadAt > 1.5 && !another && st.control == 0)
            {
                s.spawnPosted = true;
                const uint8_t id = s.playerId;
                const uint32_t entry = s.entry;
                const uint32_t gen = s.gen;
                const Target where = *tg;
                postSpawn(
                    entry, where.pos, where.yaw,
                    [id, entry, gen](uint32_t obj) {
                        if (obj)
                        {
                            std::printf("[puppets] player %u spawned as entry %04X -> %08X\n", id + 1, entry, obj);
                            std::fflush(stdout);
                        }
                        std::lock_guard<std::mutex> lock(g_mutex);
                        bool mine = false;
                        for (Slot &x : g_slots)
                            if (x.active && x.pending && x.gen == gen)
                            {
                                mine = true;
                                x.pending = false;
                                x.object = obj;
                                if (!obj)
                                    x = Slot{}; // failed; tried again next update
                            }
                        if (!mine && obj)
                        {
                            // Its slot went while it was being made: nobody
                            // follows this one, so it goes too.
                            std::printf("[puppets] entry %04X object %08X is nobody's: removing it\n", entry, obj);
                            std::fflush(stdout);
                            postLeave(obj);
                        }
                    },
                    [gen](const uint8_t *ram) {
                        const kh2state::State now = kh2state::read(ram);
                        std::lock_guard<std::mutex> lock(g_mutex);
                        for (const Slot &x : g_slots)
                            if (x.active && x.pending && x.gen == gen)
                                return x.world == now.now.world && x.room == now.now.room && now.control == 0;
                        return false;
                    });
            }
            continue;
        }
        static const bool kLog = std::getenv("KH2_PUPPET_LOG") != nullptr;
        static double lastLog = 0;
        if (kLog && s.spawned && t - lastLog > 0.5)
        {
            lastLog = t;
            auto dump = [&](const char *who, uint32_t obj) {
                std::printf("[puppets] %s %08X motion:", who, obj);
                for (uint32_t i = 0; i < 0x60; i += 4)
                {
                    uint32_t v;
                    std::memcpy(&v, rdram + ((obj + kh2state::addr::ObjMotion + i) & 0x01FFFFFFu), 4);
                    std::printf(" %08X", v);
                }
                std::printf("\n");
            };
            std::printf("[puppets] target motion %u\n", tg->motion);
            dump("puppet", s.object);
            uint32_t me;
            std::memcpy(&me, rdram + kh2state::addr::PlayerPtr, 4);
            if (me)
                dump("me", me);
            std::fflush(stdout);
        }
        // Our own puppets also play the player's motions. Their NPC
        // routine is off (it would start its own idle every frame: the
        // puppet glided along in it), and the motion is started again if
        // something else changed it.
        if (s.spawned)
        {
            constexpr uint32_t kObjFlags = 0x10C, kNoAct = 0x200000u;
            uint32_t flags;
            std::memcpy(&flags, rdram + ((s.object + kObjFlags) & 0x01FFFFFFu), 4);
            if (!(flags & kNoAct))
            {
                flags |= kNoAct;
                std::memcpy(const_cast<uint8_t *>(rdram) + ((s.object + kObjFlags) & 0x01FFFFFFu), &flags, 4);
            }
        }
        uint32_t playing = 0;
        if (s.spawned)
            std::memcpy(&playing, rdram + ((s.object + kh2state::addr::ObjMotionIndex) & 0x01FFFFFFu), 4);
        ++s.sinceMotion;
        if (s.spawned && (tg->motion != s.motion || (playing != tg->motion && s.sinceMotion > 4)))
        {
            s.sinceMotion = 0;
            s.motion = tg->motion;
            const uint32_t obj = s.object;
            const uint32_t motion = tg->motion;
            postMotion(obj, motion, 4.0f);
        }
    }
    // New players in our room get a puppet.
    if (g_enabled)
        for (const Target &tg : targets)
        {
            if (tg.world != st.now.world || tg.room != st.now.room)
                continue;
            bool have = false;
            for (const Slot &s : g_slots)
                have = have || (s.active && s.playerId == tg.playerId);
            if (have)
                continue;
            Slot *free = nullptr;
            for (Slot &s : g_slots)
                if (!s.active && !free)
                    free = &s;
            if (!free)
                break;
            const uint32_t entry = g_mode == Mode::Spawn && tg.model ? kPuppetEntries[free - g_slots] : 0;
            if (entry)
            {
                // Spawn mode: dress the slot's entry as their character and
                // load its files first.
                *free = Slot{};
                free->active = free->spawned = free->pending = true;
                free->playerId = tg.playerId;
                free->gen = ++g_gen;
                free->world = tg.world;
                free->room = tg.room;
                free->entry = entry;
                free->loadAt = t;
                std::snprintf(free->name, sizeof(free->name), "puppet %04X", tg.model);
                std::memcpy(free->pos, tg.pos, sizeof(free->pos));
                free->yaw = tg.yaw;
                postDress(entry, tg.model);
                // The files load from when the request job runs (it waits
                // with every other job while the player is away), not from now.
                const uint32_t gen = free->gen;
                preload(entry, [gen]() {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    for (Slot &x : g_slots)
                        if (x.active && x.gen == gen)
                        {
                            x.loadRequested = true;
                            x.loadAt = now();
                        }
                });
                any = true;
                continue;
            }
            // Borrow mode: the first NPC in the room nobody uses.
            for (const kh2state::ActorInfo &a : haveActors())
            {
                if (!usable(a))
                    continue;
                bool taken = false;
                for (const Slot &s : g_slots)
                    taken = taken || (s.active && s.object == a.address);
                if (taken)
                    continue;
                *free = Slot{};
                free->active = true;
                free->playerId = tg.playerId;
                free->object = a.address;
                std::memcpy(free->name, a.name, sizeof(free->name));
                std::memcpy(free->pos, tg.pos, sizeof(free->pos));
                free->yaw = tg.yaw;
                std::printf("[puppets] player %u borrows %s (%08X)\n", tg.playerId + 1, a.name, a.address);
                any = true;
                break;
            }
        }
    g_any = any;
    // What each puppet's motion may be changed to (see changeHook).
    for (size_t i = 0; i < kMaxPuppets; ++i)
    {
        const Slot &s = g_slots[i];
        const bool on = s.active && s.spawned && !s.pending && s.object;
        int32_t want = -1;
        if (on)
            for (const Target &x : targets)
                if (x.playerId == s.playerId)
                    want = x.motion;
        g_guards[i].wanted.store(want, std::memory_order_relaxed);
        g_guards[i].motion.store(on ? s.object + kh2state::addr::ObjMotion : 0, std::memory_order_relaxed);
    }
}

void requestPreload(uint32_t entryId) { preload(entryId, {}); }

void requestFormLoad(uint32_t entryId, uint32_t kGroup, uint16_t weapon)
{
    // As the drive itself does for Sora (FUN_001B65E0): the form's entry is
    // read into a cache group of its own (0x1388 for Sora; 0x1387 here),
    // FUN_0016EB48(entry, group, 4, 7), then CACHE_BUFF::Flush. Read into the
    // room's general group (-1, as requestPreload does) a form's files took
    // the place of things the room's objects still used, and they crashed.
    constexpr uint32_t kReadRequest = 0x0016EB48;
    constexpr uint32_t kCacheFlush = 0x00170888;
    // (0x1387: just under the form groups. In 0x1389 a drive starting here
    // (CACHE_BUFF::Clear(0x1388): all form groups made old) between the
    // read and the avatar being made let our own form's reads take the
    // room of those files: the avatar was made without its model and was
    // drawn from garbage.)
    auto step = std::make_shared<int>(0);
    kh2guest::post([entryId, kGroup, step, weapon](const kh2guest::Env &env, uint32_t, bool) -> std::optional<kh2guest::Call> {
        if (*step == 0)
            ensurePrivateTable(env.rdram);
        switch ((*step)++)
        {
        case 0:
            g_weaponFor.store(weapon, std::memory_order_relaxed); // (the request reads the look's Keyblade too)
            return kh2guest::Call{kReadRequest, {entryId, kGroup, 4u, 7u}, {}};
        case 1:
            if (weapon)
                g_weaponFor.store(0, std::memory_order_relaxed);
            return kh2guest::Call{kCacheFlush, {0u}, {}};
        default:
            std::printf("[puppets] requested loading form look %04X (cache group %04X)\n", entryId, kGroup);
            std::fflush(stdout);
            return std::nullopt;
        }
    });
}

namespace
{
void preload(uint32_t entryId, std::function<void()> requested)
{
    // As a room's spawn list does (FUN_00199D38): the objentry's read request
    // (model, textures, motions into the cache buffer), then
    // CACHE_BUFF::Flush(nullptr), as the script's trap_file_flush does, which
    // starts the reads; a request alone just waits for the next room load.
    constexpr uint32_t kEntryRequest = 0x0016ED50; // (entry id, -1, 0x1E)
    constexpr uint32_t kCacheFlush = 0x00170888;   // YS::CACHE_BUFF::Flush(TASK*)
    auto step = std::make_shared<int>(0);
    kh2guest::post([entryId, step, requested](const kh2guest::Env &env, uint32_t, bool) -> std::optional<kh2guest::Call> {
        if (*step == 0)
            ensurePrivateTable(env.rdram);
        switch ((*step)++)
        {
        case 0:
            return kh2guest::Call{kEntryRequest, {entryId, 0xFFFFFFFFu, 0x1Eu}, {}};
        case 1:
            return kh2guest::Call{kCacheFlush, {0u}, {}};
        default:
            std::printf("[puppets] requested loading entry %04X\n", entryId);
            std::fflush(stdout);
            if (requested)
                requested();
            return std::nullopt;
        }
    });
}
} // namespace

void requestDress(uint32_t puppetEntry, uint32_t lookEntry) { postDress(puppetEntry, lookEntry); }
uint32_t summonEntry(int i) { return i >= 0 && i < 2 ? kTableIds[2 + i] : 0; }

void postMotion(uint32_t obj, uint32_t id, float blend)
{
    // YS::MOTION::is_exist first: a motion the object's set does not have
    // (a player's reaction-command motions on a stand-in) made change()
    // jump through garbage.
    constexpr uint32_t kMotionIsExist = 0x001805A8;
    auto step = std::make_shared<int>(0);
    kh2guest::post([obj, id, blend, step](const kh2guest::Env &env, uint32_t result, bool) -> std::optional<kh2guest::Call> {
        auto live = [&] {
            for (const kh2state::ActorInfo &a : kh2state::actors(env.rdram))
                if (a.address == obj)
                    return true;
            return false;
        };
        switch ((*step)++)
        {
        case 0:
            if (!live())
                return std::nullopt;
            return kh2guest::Call{kMotionIsExist, {obj + kh2state::addr::ObjMotion, id}, {}};
        case 1:
            if (std::getenv("KH2_MOTION_LOG"))
            {
                std::printf("[motion] %08X motion %u exists: %u\n", obj, id, result);
                std::fflush(stdout);
            }
            if (!(result & 1u) || !live())
                return std::nullopt;
            return kh2guest::Call{kMotionChange, {obj + kh2state::addr::ObjMotion, id}, {blend, 0.0f}};
        default:
            return std::nullopt;
        }
    });
}

void spawnAt(uint32_t entryId, const float pos[3], float yaw, std::function<void(uint32_t)> done, int32_t serial,
             std::function<bool(const uint8_t *)> wanted, uint16_t weapon)
{
    postSpawn(entryId, pos, yaw, std::move(done), std::move(wanted), serial, weapon);
}

uint16_t ownWeaponEntry() { return uint16_t(g_ownWeapon.load(std::memory_order_relaxed)); }

void setOverrides(std::vector<Override> overrides, int channel)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_overrides[channel < 0 || channel > 3 ? 0 : channel] = std::move(overrides);
    g_anyOverride = !g_overrides[0].empty() || !g_overrides[1].empty() || !g_overrides[2].empty() ||
                    !g_overrides[3].empty();
}

void setMotionGuards(const std::vector<std::pair<uint32_t, int32_t>> &objects, int channel)
{
    for (size_t i = 0; i < 2; ++i)
    {
        Guard &g = g_guards[kMaxPuppets + (channel == 2 ? 4 : channel == 1 ? 2 : 0) + i];
        const bool on = i < objects.size() && objects[i].first;
        g.wanted.store(on ? objects[i].second : -1, std::memory_order_relaxed);
        g.motion.store(on ? objects[i].first + kh2state::addr::ObjMotion : 0, std::memory_order_relaxed);
    }
}

void remove(uint32_t obj) { postLeave(obj); }

std::atomic<uint32_t> g_leavingNow{0};
uint32_t leavingNow() { return g_leavingNow.load(std::memory_order_relaxed); }
void removeKeeping(uint32_t obj, std::vector<uint32_t> keep, std::function<bool(uint32_t)> gone)
{
    auto before = std::make_shared<std::vector<uint32_t>>();
    kh2guest::post([obj, keep, before, gone](const kh2guest::Env &env, uint32_t, bool first) -> std::optional<kh2guest::Call> {
        if (!first)
        {
            g_leavingNow.store(0, std::memory_order_relaxed);
            // Put back what the leave cleared (a player-class object's leave
            // clears the game's player pointers, also when they are not it).
            for (size_t i = 0; i < keep.size() && i < before->size(); ++i)
            {
                uint32_t now = 0;
                std::memcpy(&now, env.host(keep[i]), 4);
                if (now != (*before)[i] && (*before)[i] != obj && (now == 0 || now == obj))
                {
                    std::printf("[puppets] %08X's leave changed %08X (%08X -> %08X): put back\n", obj, keep[i],
                                (*before)[i], now);
                    std::fflush(stdout);
                    std::memcpy(env.host(keep[i]), &(*before)[i], 4);
                }
            }
            return std::nullopt;
        }
        bool live = false;
        for (const kh2state::ActorInfo &a : kh2state::actors(env.rdram))
            live = live || a.address == obj;
        if (!live || (gone && gone(obj))) // (gone: the game tore it down itself already)
            return std::nullopt;
        uint32_t vt = 0, fn = 0;
        std::memcpy(&vt, env.host(obj), 4);
        if (vt >= 0x00100000u && vt < 0x02000000u)
            std::memcpy(&fn, env.host(vt + kVtableLeave), 4);
        if (!fn)
            return std::nullopt;
        before->clear();
        for (uint32_t a : keep)
        {
            uint32_t v = 0;
            std::memcpy(&v, env.host(a), 4);
            before->push_back(v);
        }
        g_leavingNow.store(obj, std::memory_order_relaxed);
        if (std::getenv("KH2_LEAVE_LOG"))
        {
            std::printf("[puppets] leave of %08X: vtable %08X, its leave %08X\n", obj, vt, fn);
            std::fflush(stdout);
        }
        return kh2guest::Call{fn, {obj}, {}};
    });
}

void watchStall(const uint8_t *rdram, PS2Runtime &runtime)
{
    static int64_t reportedFor = 0;
    static int reports = 0;
    const int64_t last = g_lastWalkMs.load(std::memory_order_relaxed);
    if (!last || last == reportedFor || wallMs() - last < 4000 || reports >= 6)
        return;
    const auto word = [&](uint32_t a) {
        uint32_t v;
        std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4);
        return v;
    };
    const auto ok = [](uint32_t a) { return a >= 0x00100000u && a < 0x02000000u && !(a & 3); };
    if (!word(kh2state::addr::PlayerPtr))
        return; // (no player: a load, a cutscene)
    reportedFor = last;
    ++reports;
    std::printf("[stall] the game has not gone through its objects for 4 s (a pause menu looks like this too)\n");
    const EeKernelSnapshot k = runtime.eeScheduler().snapshot();
    for (const EeThreadSnapshot &t : k.threads)
        std::printf("[stall]   thread #%d pc %08X ra %08X sp %08X status %d wait %d/%d%s\n", t.id, t.pc, t.ra, t.sp,
                    int(t.status), int(t.waitReason), t.waitId, t.id == k.runningThreadId ? " (running)" : "");
    const uint32_t cur = word(0x00351210u);
    std::printf("[stall]   object in hand %08X; player %08X; job part way %d\n", cur, word(kh2state::addr::PlayerPtr),
                int(kh2guest::busy()));
    const auto line = [&](const char *what, uint32_t o) {
        const uint32_t holder = ok(o) ? word(o + kObjHolder) : 0;
        const uint32_t rec = ok(o) ? word(o + 0x8) : 0;
        std::printf("[stall]   %s %08X entry %04X flags %08X state %08X holder %08X (its flags %08X state %08X)\n", what, o,
                    ok(rec) ? word(rec) & 0xFFFF : 0, ok(o) ? word(o + 0x10C) : 0, ok(o) ? word(o + kObjState) : 0, holder,
                    ok(holder) ? word(holder + 0x10C) : 0, ok(holder) ? word(holder + kObjState) : 0);
    };
    if (ok(cur))
        line("in hand:", cur);
    int n = 0;
    for (uint32_t o = word(kCalcList); ok(o) && n < 40; o = word(o + kCalcNext), ++n)
        line("motion list:", o);
    n = 0;
    int all = 0;
    for (uint32_t o = word(0x01D48DA0u); ok(o) && all < 400; o = word(o + 0x8B4), ++all)
        if ((!(word(o + kObjState) & 0x800u) || word(o + kObjHolder)) && n++ < 40)
            line("object (not updated, or held):", o);
    std::printf("[stall]   %d object(s) in all\n", all);
    std::fflush(stdout);
}

void setMode(Mode mode) { g_mode = mode; }
Mode mode() { return g_mode; }

std::vector<Assignment> assignments()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<Assignment> out;
    for (const Slot &s : g_slots)
        if (s.active)
        {
            Assignment a{s.playerId, s.object, {}};
            std::memcpy(a.name, s.name, sizeof(a.name));
            out.push_back(a);
        }
    return out;
}
} // namespace kh2puppets
