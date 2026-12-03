#include "enemies.h"

#include "downed.h"
#include "hits.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <utility>

#include "game_state.h"
#include "formcache.h"
#include "guest_call.h"
#include "partners.h"
#include "puppets.h"
#include "hle_call.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

namespace kh2enemies
{
namespace
{
constexpr uint32_t kObjSheet = 0x48C;      // YS::SHEET*
constexpr uint32_t kObjSpawnRecord = 0x81C; // UNIT_DATA_OBJ* (the room's spawn entry)
constexpr uint32_t kRecordSerial = 0x1E;
constexpr uint32_t kVtableAddHp = 0x78;   // (obj, amount, sheet index, flag)
constexpr uint32_t kObjFlags = 0x10C;      // 0x200000: may not act (its AI does nothing)
constexpr uint32_t kNoAct = 0x200000u;
// What an enemy's script makes of it besides its motion: its scale (three
// floats; a Shadow goes to 0.1 high as it sinks into the floor and back as
// it rises) and state bits (the low half of this word: 0x0A on a Shadow from
// when it starts to sink until it is up again, when it cannot be hit). A
// client's copy runs no script, so it has the host's (EnemyState).
constexpr uint32_t kObjScale = 0x30, kObjState = 0x108;
constexpr uint32_t kMotionChange = 0x0017F540; // YS::MOTION::change(MOTION*, id, blend, start)

// Clients' copies of the host's enemies are puppets: their own AI is off and
// they play the host's motions (KH2_ENEMY_AI=1 keeps their AI, as before).
bool puppetEnemies()
{
    static const bool keepAi = [] {
        const char *e = std::getenv("KH2_ENEMY_AI");
        return e && *e == '1';
    }();
    return !keepAi;
}

template <typename T> T rd(const uint8_t *ram, uint32_t a)
{
    T v;
    std::memcpy(&v, ram + (a & 0x01FFFFFFu), sizeof(T));
    return v;
}
template <typename T> void wr(uint8_t *ram, uint32_t a, T v) { std::memcpy(ram + (a & 0x01FFFFFFu), &v, sizeof(T)); }
bool inRam(uint32_t a) { return a >= 0x00100000u && a < 0x02000000u; }

std::mutex g_mutex;
kh2net::EnemyStates g_host; // latest from the host
double g_hostTime = -1;
struct Follow
{
    float shown[3] = {0, 0, 0};
    float yaw = 0;
    bool placed = false;
    int32_t expectedHp = -1; // what our copy should have, as far as we know
    bool killed = false;
    uint32_t object = 0;     // our copy
    uint16_t entry = 0;      // its objentry id
    bool frozen = false;     // we turned its AI off
    uint32_t flagsBefore = 0;
    uint16_t motion = 0xFFFF; // the host's motion we last started on it
    int sinceMotion = 0;
    double holdUntil = 0;    // our player just hit it: let its own reaction play
    bool holding = false;
    double killedAt = -1;    // when we finished it off (its body should go soon after)
    bool removed = false;    // we had to take the body away ourselves
    double firstSeen = -1;   // when our game made it (one the host never has goes)
    double askedHost = -100; // ... after the host was asked to make it too
    double hostDeadAt = -1;  // when the host's first said 0 HP (its killing blow should follow)
    bool ownKill = false;    // our player's blow killed it (hits.cpp gave it its AI back)
};
std::map<int16_t, Follow> g_follow;   // by serial, this room
std::map<uint32_t, double> g_killed;  // objects we finished off this room (when), whatever their serial
// The host's enemies this room has had (serial -> entry): one gone from the
// host died there, and our game's own of that serial (made when we walked
// into the same trigger later) dies too, rather than being fought alone.
std::map<int16_t, uint16_t> g_hostSeen;
// A wave fight's next group can take the serials of the last one's (its
// spawn list numbers each group's enemies alike): a serial gone from the
// host's list and back is a new enemy. Ours of the old one (its dying body,
// the copy we made) are of the past then: g_absent holds serials gone on
// the host, g_old the objects of an earlier enemy of a serial.
std::set<int16_t> g_absent;
std::set<uint32_t> g_old;
// Copies we make of host enemies our game has not made (a wave the host set
// off): by serial.
struct Made
{
    double askedAt = 0;   // its files were requested
    bool posted = false;  // the spawn job is queued
    double postedAt = 0;
    uint32_t object = 0;  // what it made (0: not yet / failed)
};
std::map<int16_t, Made> g_made;
std::vector<Request> g_requests;      // client: enemies of ours alone, for the host to make
std::set<int16_t> g_hostHad;          // host: serials our game has had in this room
uint16_t g_hostHadRoom = 0xFFFF;
std::map<uint16_t, double> g_preloaded; // entry -> when its files were requested, this room
std::set<uint16_t> g_cached; // entries read into kh2formcache's batches instead (our player in a form), this room
std::vector<std::pair<uint32_t, uint32_t>> g_thaw; // (object, flags before) to give their AI back
uint16_t g_followRoom = 0xFFFF;
double g_sharedSince = -1; // when the host and we were first both in this room (clientTick)

// A client's own enemies: once the host and we have shared a room for a few
// seconds (its spawn list has run on both), the room's later spawns of
// enemies and bosses (waves, a mission's next group) are the host's to make;
// ours come as copies of theirs (makeMissing). FUN_00199890(record, group,
// pos), the step under YS::UNIT_DATA_OBJ::appear that calls the object
// factory, then makes nothing (its callers take a null object).
constexpr uint32_t kSpawnUnit = 0x00199890;
PS2Runtime::RecompiledFunction g_spawnUnit = nullptr;
std::atomic<bool> g_hostSpawns{false};

// (A spawn of ours for the host's enemy: let through, makeNative.)
std::atomic<int32_t> g_allowSerial{-1};

// The room's spawn data as the game holds it: its units (0x01C60588, 12
// bytes each: name, flags, YS::UNIT_GROUP*; their number at 0x0034ED00), a
// group's data at +8 (its type at +0: 2 spawns when the player walks into
// one of its areas, FUN_0019A808; object records' number u16 at +4) and its
// object records at +0x24 (0x40 each: entry +0, place +4, serial +0x1E).
constexpr uint32_t kUnits = 0x01C60588u, kUnitCount = 0x0034ED00u, kUnitSize = 0xC;
constexpr uint32_t kGroupData = 8, kGroupRecords = 0x24;
// Our own spawn record of a serial and entry, and its group; 0 if the
// room's programs here have none.
uint32_t findRecord(const uint8_t *rdram, int16_t serial, uint16_t entry, uint32_t &groupOut)
{
    const int32_t units = rd<int32_t>(rdram, kUnitCount);
    for (int32_t u = 0; u < units && u < 64; ++u)
    {
        const uint32_t group = rd<uint32_t>(rdram, kUnits + u * kUnitSize + 8);
        if (!inRam(group))
            continue;
        const uint32_t data = rd<uint32_t>(rdram, group + kGroupData);
        const uint32_t records = rd<uint32_t>(rdram, group + kGroupRecords);
        if (!inRam(data) || !inRam(records))
            continue;
        const uint32_t count = rd<uint16_t>(rdram, data + 4);
        for (uint32_t i = 0; i < count && i < 256; ++i)
        {
            const uint32_t r = records + i * 0x40;
            if ((rd<uint32_t>(rdram, r) & 0xFFFF) == entry && rd<int16_t>(rdram, r + kRecordSerial) == serial)
            {
                groupOut = group;
                return r;
            }
        }
    }
    return 0;
}

// An enemy made the game's own way from this game's spawn record of it: the
// group's count of it (FUN_0019AB30(group, serial), as the game's own
// spawns do first) and FUN_00199890(record, group, place). It belongs to
// its group here as on the host, with its arguments, and needs no files
// read: the room's own enemies were read with the room.
constexpr uint32_t kGroupCount = 0x0019AB30u;
void makeNative(int16_t serial, uint16_t entry, const float pos[3], uint16_t room, std::function<void(uint32_t)> done)
{
    struct State
    {
        int step = 0;
        uint32_t record = 0, group = 0;
        float pos[3];
    };
    auto st = std::make_shared<State>();
    std::memcpy(st->pos, pos, sizeof(st->pos));
    kh2guest::post([st, serial, entry, room, done](const kh2guest::Env &env, uint32_t result, bool) -> std::optional<kh2guest::Call> {
        const auto finish = [&](uint32_t obj) -> std::optional<kh2guest::Call> {
            g_allowSerial = -1;
            if (done)
                done(obj);
            return std::nullopt;
        };
        switch (st->step++)
        {
        case 0:
        {
            const kh2state::State now = kh2state::read(env.rdram);
            if (uint16_t(now.now.world << 8 | now.now.room) != room || rd<uint32_t>(env.rdram, kh2state::addr::MapJumpTask))
                return finish(0);
            for (const Local &e : scan(env.rdram))
                if (e.serial == serial && e.entry == entry)
                    return finish(0); // (here meanwhile)
            st->record = findRecord(env.rdram, serial, entry, st->group);
            if (!st->record)
                return finish(0);
            return kh2guest::Call{kGroupCount, {st->group, uint32_t(uint16_t(serial))}, {}};
        }
        case 1:
        {
            const float p[4] = {st->pos[0], st->pos[1], st->pos[2], 1.0f};
            std::memcpy(env.host(env.scratch), p, 16);
            g_allowSerial = serial;
            return kh2guest::Call{kSpawnUnit, {st->record, st->group, env.scratch}, {}};
        }
        default:
            return finish(result);
        }
    });
}

// Host: where the other players in our room are (coop.cpp, every tick).
std::mutex g_othersMutex;
std::vector<std::array<float, 3>> g_others;
std::vector<uint32_t> g_otherObjects; // their avatars here (0: none), as g_others
std::atomic<bool> g_anyOthers{false};
// A spawn group's areas ask "is the player in here?" each frame
// (FUN_0019A048: the area's method at vtable +8, (area, place), one of the
// three below, called with the group in s1 and returning to 0x0019A170).
// On the host, for a group that spawns enemies (type 2), the answer is yes
// when any player is: whoever walks into a trigger sets the host's spawn
// off, and the host's game makes the enemies for everyone.
constexpr uint32_t kAreaTests[3] = {0x001DB298u, 0x00321B20u, 0x001DB368u};
constexpr uint32_t kAreaTestReturn = 0x0019A170u;
PS2Runtime::RecompiledFunction g_areaTest[3] = {};
void areaTest(int which, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t area = getRegU32(ctx, 4), place = getRegU32(ctx, 5), ra = getRegU32(ctx, 31);
    const uint32_t group = getRegU32(ctx, 17);
    const bool entry = ctx->pc == kAreaTests[which];
    kh2::callOriginal(g_areaTest[which], rdram, ctx, runtime);
    if (!entry || !g_anyOthers.load(std::memory_order_relaxed) || ra != kAreaTestReturn || ctx->pc != ra ||
        getRegU32(ctx, 2) != 0 || !inRam(group) || !inRam(place))
        return;
    const uint32_t data = rd<uint32_t>(rdram, group + kGroupData);
    if (!inRam(data) || rd<uint8_t>(rdram, data) != 2)
        return;
    std::vector<std::array<float, 3>> others;
    {
        std::lock_guard<std::mutex> lock(g_othersMutex);
        others = g_others;
    }
    uint8_t kept[16];
    std::memcpy(kept, rdram + (place & 0x01FFFFFFu), 16);
    for (const auto &o : others)
    {
        const float p[4] = {o[0], o[1], o[2], 1.0f};
        std::memcpy(rdram + (place & 0x01FFFFFFu), p, 16);
        SET_GPR_U32(ctx, 4, area);
        SET_GPR_U32(ctx, 5, place);
        SET_GPR_U32(ctx, 31, ra);
        ctx->pc = kAreaTests[which];
        kh2::callOriginal(g_areaTest[which], rdram, ctx, runtime);
        if (ctx->pc == ra && getRegU32(ctx, 2) != 0)
        {
            static uint32_t lastGroup = 0;
            if (lastGroup != group)
            {
                lastGroup = group;
                std::printf("[enemies] another player walked into a spawn trigger (group %u): our game sets it off\n",
                            unsigned(rd<uint16_t>(rdram, data + 2)));
                std::fflush(stdout);
            }
            break;
        }
    }
    std::memcpy(rdram + (place & 0x01FFFFFFu), kept, 16);
}
void areaTest0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { areaTest(0, rdram, ctx, runtime); }
void areaTest1(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { areaTest(1, rdram, ctx, runtime); }
void areaTest2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { areaTest(2, rdram, ctx, runtime); }

// Whom an enemy goes for. Each enemy keeps "its player" as a target of its
// own (YS::TARGET at +0x9F4: the object at +0, the search kind at +0xC),
// set once as it is made (FUN_001D7E00: search kind 2, the game's player,
// ours) and asked about by its script ever after: how far, which way,
// whether to wake up, whom to hit. On the host that target is kept on the
// player nearest to the enemy, ours or another player's avatar: all players
// are the same to an enemy. It changes over only for one clearly nearer
// (three quarters of the way), so two players side by side do not have it
// turning back and forth.
constexpr uint32_t kObjOwnTarget = 0x9F4;
// And its script's own idea of "the player": a script asks once, as it
// starts (the trap at 0x00171068: v[0] = YS::OBJ::GetPlayer()), and keeps
// the object in a variable of its VM for good (M_EX990: a handle at VM
// +0xA0); how far the player is, whether to wake up and whom to chase all
// come from that. The VM (in s2 while a trap runs) has its object at +0x10.
// On the host the answer is the player nearest to the asking enemy, and the
// VM's copies of it are kept on the enemy's target as that changes.
constexpr uint32_t kTrapGetPlayer = 0x00171068u, kVmOwner = 0x10, kVmVars = 0x400;
PS2Runtime::RecompiledFunction g_trapGetPlayer = nullptr;
struct ScriptOf
{
    uint32_t vm = 0;
    uint32_t given = 0; // the player object its script holds now
};
std::mutex g_scriptsMutex;
std::map<uint32_t, ScriptOf> g_scripts; // by enemy object
// The player nearest to `at`: ours, or another's avatar here.
uint32_t nearestPlayer(const uint8_t *rdram, const float at[3], uint32_t ours)
{
    float own[3];
    std::memcpy(own, rdram + ((ours + kh2state::addr::ObjPos) & 0x01FFFFFFu), 12);
    const auto dist2 = [&](const float p[3]) {
        const float x = at[0] - p[0], y = at[1] - p[1], z = at[2] - p[2];
        return x * x + y * y + z * z;
    };
    uint32_t best = ours;
    // (Ours, when down, only if nobody else is here: downed.h.)
    float bestD = kh2downed::downNow() ? 3.0e38f : dist2(own);
    std::lock_guard<std::mutex> lock(g_othersMutex);
    for (size_t i = 0; i < g_others.size() && i < g_otherObjects.size(); ++i)
    {
        const float d = dist2(g_others[i].data());
        if (g_otherObjects[i] && d < bestD)
        {
            bestD = d;
            best = g_otherObjects[i];
        }
    }
    return best;
}
bool traced(const uint8_t *rdram, uint32_t vm, int &count);
int g_traceSerial = -1; // (KH2_TRAP_LOG)
void traceHooked(const uint8_t *rdram, R5900Context *ctx, const char *what, uint32_t a, uint32_t b)
{
    int count = 0;
    if (g_traceSerial < 0 || !traced(rdram, getRegU32(ctx, 18), count))
        return;
    std::printf("[trap] -------- %3d %s %08X %08X\n", count, what, a, b);
    std::fflush(stdout);
}
// The player an enemy's script was given (0: none on record, or ours).
uint32_t givenTo(uint32_t owner)
{
    std::lock_guard<std::mutex> lock(g_scriptsMutex);
    auto it = g_scripts.find(owner);
    return it == g_scripts.end() ? 0 : it->second.given;
}
// A script looks for its target again as it goes (the search trap
// 0x001745A0: v[0] the target, v[1] -> {.., the searcher}, v[2] the kind;
// and 0x0018F140, "my target", which searches anew when it has none): kinds
// 0-2 find the game's player, ours. An enemy whose script holds another
// player gets that one as its target here too, at once (the search is
// followed by "how far is my target", and the tick's correction came too
// late for it: a Dusk woke, found its target far off and went to sleep).
constexpr uint32_t kTrapTargetSearch = 0x001745A0u, kTrapOwnTarget = 0x0018F140u;
PS2Runtime::RecompiledFunction g_trapTargetSearch = nullptr, g_trapOwnTarget = nullptr;
void keepTarget(uint8_t *rdram, uint32_t owner, uint32_t target)
{
    if (!inRam(owner) || !inRam(target) || !g_anyOthers.load(std::memory_order_relaxed))
        return;
    const uint32_t given = givenTo(owner);
    const uint32_t ours = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
    if (!given || given == ours || rd<uint32_t>(rdram, target) != ours || rd<uint32_t>(rdram, target + 0xC) > 2)
        return;
    for (const kh2state::ActorInfo &a : kh2state::actors(rdram))
        if (a.address == given)
        {
            wr<uint32_t>(rdram, target, given);
            return;
        }
}
void trapTargetSearchHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t v = getRegU32(ctx, 4);
    const bool entry = ctx->pc == kTrapTargetSearch && inRam(v);
    const uint32_t target = entry ? rd<uint32_t>(rdram, v) : 0;
    const uint32_t ref = entry ? rd<uint32_t>(rdram, v + 4) : 0;
    const uint32_t owner = inRam(ref) ? rd<uint32_t>(rdram, ref + 4) : 0;
    const uint32_t ra = getRegU32(ctx, 31);
    const uint32_t kind = entry ? rd<uint32_t>(rdram, v + 8) : 0;
    kh2::callOriginal(g_trapTargetSearch, rdram, ctx, runtime);
    if (entry && ctx->pc == ra)
    {
        const uint32_t found = inRam(target) ? rd<uint32_t>(rdram, target) : 0;
        keepTarget(rdram, owner, target);
        traceHooked(rdram, ctx, "target search: kind, found", kind, found);
        traceHooked(rdram, ctx, "target search: target now, owner", inRam(target) ? rd<uint32_t>(rdram, target) : 0, owner);
    }
}
void trapOwnTargetHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t v = getRegU32(ctx, 4);
    const bool entry = ctx->pc == kTrapOwnTarget && inRam(v);
    const uint32_t ref = entry ? rd<uint32_t>(rdram, v) : 0;
    const uint32_t owner = inRam(ref) ? rd<uint32_t>(rdram, ref + 4) : 0;
    const uint32_t ra = getRegU32(ctx, 31);
    kh2::callOriginal(g_trapOwnTarget, rdram, ctx, runtime);
    if (entry && ctx->pc == ra && inRam(owner))
    {
        const uint32_t found = rd<uint32_t>(rdram, owner + kObjOwnTarget);
        keepTarget(rdram, owner, owner + kObjOwnTarget);
        traceHooked(rdram, ctx, "own target: found, now", found, rd<uint32_t>(rdram, owner + kObjOwnTarget));
    }
}
// Which VM is an enemy's: learned from a trap every script calls with its
// own handle (v[0] -> {.., object}) all the time, "push an action"
// (0x00171D28), the VM being in s2 then. New to us, its copies of "the
// player" are put on the player nearest to it at once (the tick keeps them
// there, aimAtNearest).
// "The player", asked for by an enemy's script (trap 0x171068, no arguments):
// each of an enemy's actions runs as its own script thread (the VM in s2),
// and the thread asks for the player to measure how far away he is, e.g. a
// Dusk leaves when he is far and comes back up next to him. On the host the
// answer is the player nearest to the asking enemy, which is the thread's
// object (VM +0x38).
constexpr uint32_t kVmObject = 0x38;
bool isEnemyObject(const uint8_t *rdram, uint32_t obj)
{
    if (!inRam(obj) || (obj & 3) || obj == rd<uint32_t>(rdram, kh2state::addr::PlayerPtr) ||
        !inRam(rd<uint32_t>(rdram, obj + kObjSpawnRecord)) || rd<uint32_t>(rdram, obj + kObjOwnTarget + 0x14) != obj)
        return false;
    std::lock_guard<std::mutex> lock(g_othersMutex);
    for (uint32_t o : g_otherObjects)
        if (o == obj)
            return false;
    return true;
}
void trapGetPlayerHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t v = getRegU32(ctx, 4), vm = getRegU32(ctx, 18);
    const bool entry = ctx->pc == kTrapGetPlayer && inRam(v) && inRam(vm) && !(vm & 3);
    kh2::callOriginal(g_trapGetPlayer, rdram, ctx, runtime);
    if (!entry || !g_anyOthers.load(std::memory_order_relaxed) || ctx->pc != getRegU32(ctx, 31))
        return;
    const uint32_t ours = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
    const uint32_t asker = rd<uint32_t>(rdram, vm + kVmObject);
    if (rd<uint32_t>(rdram, v) != ours || !isEnemyObject(rdram, asker))
        return;
    float at[3];
    std::memcpy(at, rdram + ((asker + kh2state::addr::ObjPos) & 0x01FFFFFFu), 12);
    const uint32_t want = nearestPlayer(rdram, at, ours);
    if (want == ours || !inRam(want))
        return;
    wr<uint32_t>(rdram, v, want);
    static int told = 0;
    if (told++ < 5)
    {
        std::printf("[enemies] %08X's script asked for the player: the nearest one, %08X\n", asker, want);
        std::fflush(stdout);
    }
}

constexpr uint32_t kTrapActPush = 0x00171D28u;
PS2Runtime::RecompiledFunction g_trapActPush = nullptr;
// The VM's memory: from its block's start (VM +0x10) to its variables' end.
void pointScript(uint8_t *rdram, ScriptOf &sc, uint32_t want)
{
    // Off (KH2_POINT_SCRIPTS=1: as it was). It went through raw memory, from
    // up to 0x4000 bytes before the script thread it had noted to 0x400 past
    // it, and made every word that was our player's address the other
    // player's avatar. The thread it had noted was long over by then, its
    // memory another thread's or another thing's altogether: our own
    // player's script threads were made the avatar's (their object, VM
    // +0x38), so that as they ended the avatar was counted off (+0x488) and
    // our player never was, could never be destroyed, and our form change,
    // which waits for the old player to be gone, never ended (no commands, a
    // lock-on that stayed); a form change was asked for the avatar; an
    // avatar was torn down as the player. What a thread asks for is answered
    // per thread now (trapGetPlayerHook), with nothing rewritten.
    static const bool on = std::getenv("KH2_POINT_SCRIPTS") != nullptr;
    if (!on)
    {
        sc.given = want;
        return;
    }
    if (!inRam(sc.vm))
        return;
    // (Every pass, not only when the choice changes: the script may ask for
    // "the player" after we first looked, and has ours then.)
    const uint32_t ours = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
    uint32_t from = rd<uint32_t>(rdram, sc.vm + kVmOwner);
    if (!inRam(from) || from > sc.vm || sc.vm - from > 0x4000)
        from = sc.vm;
    for (uint32_t a = from; a < sc.vm + kVmVars; a += 4)
    {
        const uint32_t w = rd<uint32_t>(rdram, a);
        if (w != want && (w == sc.given || (inRam(ours) && w == ours)))
            wr<uint32_t>(rdram, a, want);
    }
    sc.given = want;
}
void trapActPushHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t v = getRegU32(ctx, 4), vm = getRegU32(ctx, 18);
    if (ctx->pc == kTrapActPush && inRam(v) && inRam(vm) && g_anyOthers.load(std::memory_order_relaxed))
    {
        const uint32_t ref = rd<uint32_t>(rdram, v);
        const uint32_t owner = inRam(ref) ? rd<uint32_t>(rdram, ref + 4) : 0;
        const uint32_t ours = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
        if (inRam(owner) && inRam(ours) && owner != ours && inRam(rd<uint32_t>(rdram, owner + kObjSpawnRecord)) &&
            rd<uint32_t>(rdram, owner + kObjOwnTarget + 0x14) == owner)
        {
            bool fresh = false;
            {
                std::lock_guard<std::mutex> lock(g_scriptsMutex);
                auto it = g_scripts.find(owner);
                fresh = it == g_scripts.end() || it->second.vm != vm;
            }
            if (fresh)
            {
                float at[3];
                std::memcpy(at, rdram + ((owner + kh2state::addr::ObjPos) & 0x01FFFFFFu), 12);
                uint32_t want = nearestPlayer(rdram, at, ours);
                bool live = want == ours;
                for (const kh2state::ActorInfo &a : kh2state::actors(rdram))
                    live = live || a.address == want;
                if (!live)
                    want = ours;
                std::lock_guard<std::mutex> lock(g_scriptsMutex);
                if (g_scripts.size() > 256)
                    g_scripts.clear();
                ScriptOf &sc = g_scripts[owner];
                sc = ScriptOf{vm, ours};
                pointScript(rdram, sc, want);
                if (want != ours && rd<uint32_t>(rdram, owner + kObjOwnTarget) == ours)
                    wr<uint32_t>(rdram, owner + kObjOwnTarget, want);
                static int told = 0;
                if (want != ours && told++ < 20)
                {
                    std::printf("[enemies] %08X's script: \"the player\" is another player (the nearest as it started)\n", owner);
                    std::fflush(stdout);
                }
            }
        }
    }
    if (ctx->pc == kTrapActPush && inRam(v))
    {
        traceHooked(rdram, ctx, "act push", rd<uint32_t>(rdram, v + 4), 0);
        if (std::getenv("KH2_TRAP_RAW"))
        {
            const uint32_t ref = rd<uint32_t>(rdram, v);
            std::printf("[rawpush] vm %08X owner %08X act %08X\n", vm, inRam(ref) ? rd<uint32_t>(rdram, ref + 4) : 0,
                        rd<uint32_t>(rdram, v + 4));
        }
    }
    kh2::callOriginal(g_trapActPush, rdram, ctx, runtime);
}

void aimAtNearest(uint8_t *rdram, const std::vector<Local> &enemies)
{
    const uint32_t ours = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
    if (!inRam(ours))
        return;
    static bool wasAiming = false;
    if (!g_anyOthers.load(std::memory_order_relaxed) && !wasAiming)
        return;
    wasAiming = g_anyOthers.load(std::memory_order_relaxed); // (one more pass when the others go: all back on ours)
    std::vector<std::array<float, 3>> places;
    std::vector<uint32_t> objects;
    {
        std::lock_guard<std::mutex> lock(g_othersMutex);
        places = g_others;
        objects = g_otherObjects;
    }
    // (Only avatars that are objects here now.)
    const std::vector<kh2state::ActorInfo> actors = kh2state::actors(rdram);
    const auto live = [&](uint32_t o) {
        for (const kh2state::ActorInfo &a : actors)
            if (a.address == o)
                return true;
        return false;
    };
    float own[3];
    std::memcpy(own, rdram + ((ours + kh2state::addr::ObjPos) & 0x01FFFFFFu), 12);
    const int32_t ownHp = inRam(rd<uint32_t>(rdram, ours + kObjSheet)) ? rd<int32_t>(rdram, rd<uint32_t>(rdram, ours + kObjSheet)) : 1;
    for (const Local &e : enemies)
    {
        const uint32_t target = e.object + kObjOwnTarget;
        const uint32_t now = rd<uint32_t>(rdram, target);
        bool aPlayer = now == ours;
        for (uint32_t o : objects)
            aPlayer = aPlayer || (o && now == o);
        // (Its own target (owner at +0x14), on a player: not another the
        // game gave it, a decoy or a partner. One left on an avatar that is
        // gone is put right too.)
        if (rd<uint32_t>(rdram, target + 0x14) != e.object || rd<uint32_t>(rdram, target + 0xC) > 2)
            continue;
        if (!aPlayer && live(now))
            continue;
        const auto dist = [&](const float p[3]) {
            const float x = e.pos[0] - p[0], y = e.pos[1] - p[1], z = e.pos[2] - p[2];
            return std::sqrt(x * x + y * y + z * z);
        };
        uint32_t best = ours;
        float bestDist = ownHp > 0 ? dist(own) : 1e9f, nowDist = now == ours ? bestDist : 1e9f;
        for (size_t i = 0; i < places.size() && i < objects.size(); ++i)
        {
            if (!objects[i] || !live(objects[i]))
                continue;
            const float d = dist(places[i].data());
            if (objects[i] == now)
                nowDist = d;
            if (d < bestDist)
            {
                bestDist = d;
                best = objects[i];
            }
        }
        // Its script's copies of "the player" go where its target is.
        const auto script = [&](uint32_t want) {
            std::lock_guard<std::mutex> lock(g_scriptsMutex);
            auto it = g_scripts.find(e.object);
            if (it != g_scripts.end())
                pointScript(rdram, it->second, want);
        };
        if (!(best != now && (nowDist >= 1e8f || bestDist < nowDist * 0.75f)))
            script(now ? now : ours);
        if (best != now && (nowDist >= 1e8f || bestDist < nowDist * 0.75f))
        {
            wr<uint32_t>(rdram, target, best);
            script(best);
            static int told = 0;
            if (told++ < 40)
            {
                std::printf("[enemies] %04X #%d goes for %s now (%.0f away; the other %.0f)\n", e.entry, e.serial,
                            best == ours ? "our player" : "another player", bestDist, nowDist);
                std::fflush(stdout);
            }
        }
    }
}

// "Am I off the screen?" (the scripts' trap FUN_001737B8(v): v[0] ->
// {.., object}, answered into v[0] and v0 by YS::OBJ::is_culling, a test
// against the camera's view). A Dusk off the screen right after it appears
// stands still, cannot be hit and soon leaves. The screen is the host's
// alone. On the host, with other players in the room, an enemy is never off
// the screen: someone may be looking at it, and one that slept and left on
// the host was gone for whoever stood next to it.
constexpr uint32_t kTrapIsCulling = 0x001737B8u;
PS2Runtime::RecompiledFunction g_trapIsCulling = nullptr;
void trapIsCullingHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t v = getRegU32(ctx, 4);
    const bool entry = ctx->pc == kTrapIsCulling;
    const uint32_t ref = entry && inRam(v) ? rd<uint32_t>(rdram, v) : 0;
    const uint32_t obj = inRam(ref) ? rd<uint32_t>(rdram, ref + 4) : 0;
    // (Answered here, without the game's test: v[0] and v0, and back.)
    if (entry && inRam(obj) && g_anyOthers.load(std::memory_order_relaxed) &&
        inRam(rd<uint32_t>(rdram, obj + kObjSpawnRecord)))
    {
        traceHooked(rdram, ctx, "is_culling answered 0 for", obj, 0);
        wr<uint32_t>(rdram, v, 0);
        setReturnU32(ctx, 0);
        ctx->pc = getRegU32(ctx, 31);
        return;
    }
    kh2::callOriginal(g_trapIsCulling, rdram, ctx, runtime);
    if (entry && inRam(obj) && inRam(rd<uint32_t>(rdram, obj + kObjSpawnRecord)) &&
        rd<int16_t>(rdram, rd<uint32_t>(rdram, obj + kObjSpawnRecord) + kRecordSerial) == g_traceSerial)
    {
        static uint32_t last = 0xFFFFFFFFu;
        if (last != rd<uint32_t>(rdram, v))
        {
            last = rd<uint32_t>(rdram, v);
            std::printf("[trap] is_culling -> %u (returned %d)\n", last, int(ctx->pc == getRegU32(ctx, 31)));
            std::fflush(stdout);
        }
    }
    if (!entry || !inRam(obj) || !g_anyOthers.load(std::memory_order_relaxed) || ctx->pc != getRegU32(ctx, 31) ||
        rd<uint32_t>(rdram, v) == 0 || !inRam(rd<uint32_t>(rdram, obj + kObjSpawnRecord)))
    {
        if (g_traceSerial >= 0 && entry && rd<uint32_t>(rdram, v) != 0)
        {
            static int n = 0;
            if (n++ < 20)
                std::printf("[trap] is_culling of %08X left at 1: others %d returned %d record %08X\n", obj,
                            int(g_anyOthers.load()), int(ctx->pc == getRegU32(ctx, 31)),
                            inRam(obj) ? rd<uint32_t>(rdram, obj + kObjSpawnRecord) : 0);
            std::fflush(stdout);
        }
        return;
    }
    wr<uint32_t>(rdram, v, 0);
    setReturnU32(ctx, 0);
    if (g_traceSerial >= 0)
    {
        static int n = 0;
        if (n++ < 20)
            std::printf("[trap] is_culling of %08X answered 0 (v %08X)\n", obj, v);
        std::fflush(stdout);
    }
}

// An enemy's script fades it out and takes it away when the player is not
// around (the script's fade-out trap, FUN_00171E00(v): v[0] -> {.., object};
// a Dusk nobody comes near gives up within a second). The script only knows
// our own player. On the host, with another player nearer to the enemy than
// ours is, it stays: the spawn that player set off (areaTest) would
// otherwise be made, taken away and made again for as long as they stood
// there, and nobody near it ever saw an enemy.
constexpr uint32_t kTrapFadeOut = 0x00171E00u;
constexpr float kOtherPlayerNear = 3000.0f;
PS2Runtime::RecompiledFunction g_trapFadeOut = nullptr;
void trapFadeOutHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kTrapFadeOut && g_anyOthers.load(std::memory_order_relaxed))
    {
        const uint32_t v = getRegU32(ctx, 4);
        const uint32_t ref = inRam(v) ? rd<uint32_t>(rdram, v) : 0;
        const uint32_t obj = inRam(ref) ? rd<uint32_t>(rdram, ref + 4) : 0;
        const uint32_t rec = inRam(obj) ? rd<uint32_t>(rdram, obj + kObjSpawnRecord) : 0;
        const uint32_t player = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
        if (inRam(rec) && rd<uint8_t>(rdram, rec + 0x1C) == 2 && inRam(player) && obj != player)
        {
            const auto place = [&](uint32_t o, float out[3]) {
                std::memcpy(out, rdram + ((o + kh2state::addr::ObjPos) & 0x01FFFFFFu), 12);
            };
            const auto dist = [](const float a[3], const float b[3]) {
                const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
                return std::sqrt(x * x + y * y + z * z);
            };
            float at[3], ours[3];
            place(obj, at);
            place(player, ours);
            const float own = dist(at, ours);
            bool stay = false;
            {
                std::lock_guard<std::mutex> lock(g_othersMutex);
                for (const auto &o : g_others)
                {
                    const float d = dist(at, o.data());
                    stay = stay || (d < own && d < kOtherPlayerNear);
                }
            }
            if (stay)
            {
                static uint32_t last = 0;
                if (last != obj)
                {
                    last = obj;
                    std::printf("[enemies] %08X would leave (our player is far): another player is near, it stays\n", obj);
                    std::fflush(stdout);
                }
                ctx->pc = getRegU32(ctx, 31);
                return;
            }
        }
    }
    kh2::callOriginal(g_trapFadeOut, rdram, ctx, runtime);
}

// Diagnostics (KH2_TRAP_LOG=<serial>): what the script traps below answer
// for the enemy of that serial, each time an answer changes.
constexpr uint32_t kTracedTraps[] = {0x0016D2A0u, 0x0016D2D0u, 0x0016D340u, 0x0016D3C8u, 0x0016D450u, 0x0016D558u, 0x0016D588u, 0x0016D5D0u, 0x0016D700u, 0x0016D728u, 0x0016DC80u, 0x0016DD28u, 0x0016DDA8u, 0x0016DE08u, 0x0016E2F0u, 0x0016E378u, 0x0016E540u, 0x0016E558u, 0x0016E568u, 0x0016E598u, 0x0016E5C8u, 0x00170F58u, 0x00171068u, 0x00171150u, 0x00171180u, 0x001711B0u, 0x001711E0u, 0x00171210u, 0x00171258u, 0x00171268u, 0x001712B0u, 0x00171418u, 0x00171518u, 0x00171930u, 0x00171CE8u, 0x00171D08u, 0x00171D50u, 0x00171DA0u, 0x00171F00u, 0x00172158u, 0x001722E8u, 0x001723D0u, 0x00172440u, 0x00172488u, 0x001725A0u, 0x00172648u, 0x00172688u, 0x00172EE8u, 0x00172F00u, 0x00172F50u, 0x00173258u, 0x001737E8u, 0x00173878u, 0x00173918u, 0x00173980u, 0x001739B8u, 0x00173A20u, 0x00173A40u, 0x00173A60u, 0x00173A98u, 0x00173AD0u, 0x00173AE8u, 0x00173BF8u, 0x00173C18u, 0x00173C38u, 0x00173E10u, 0x00173E38u, 0x00173F08u, 0x00174138u, 0x00174168u, 0x00174518u, 0x00174558u, 0x001745C8u, 0x001745F8u, 0x001746C8u, 0x001746F8u, 0x00174758u, 0x001748F8u, 0x00174970u, 0x00175438u, 0x0018F1C0u, 0x0018F200u, 0x0018F328u, 0x0018F4C0u, 0x0018FC20u, 0x0018FC80u, 0x0018FDB0u};
constexpr size_t kTracedCount = sizeof(kTracedTraps) / sizeof(kTracedTraps[0]);
PS2Runtime::RecompiledFunction g_tracedOrig[kTracedCount] = {};
// (Every call a traced enemy's script makes, in order: the VM in s2 is its
// script's, known from trapActPushHook's record.)
uint32_t tracedOwner(uint32_t vm)
{
    std::lock_guard<std::mutex> lock(g_scriptsMutex);
    for (const auto &[obj, sc] : g_scripts)
        if (sc.vm == vm)
            return obj;
    return 0;
}
bool traced(const uint8_t *rdram, uint32_t vm, int &count)
{
    static std::map<uint32_t, int> counts; // by owner object
    const uint32_t owner = tracedOwner(vm);
    if (!inRam(owner))
        return false;
    const uint32_t rec = rd<uint32_t>(rdram, owner + kObjSpawnRecord);
    if (!inRam(rec) || rd<int16_t>(rdram, rec + kRecordSerial) != g_traceSerial)
        return false;
    if (counts.size() > 3 && !counts.count(owner))
        return false; // (the first few of that serial)
    count = ++counts[owner];
    return count < 500;
}
void traceTrap(size_t n, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t v = getRegU32(ctx, 4), vm = getRegU32(ctx, 18);
    const bool entry = ctx->pc == kTracedTraps[n] && inRam(v);
    uint32_t w[3] = {};
    if (entry)
        std::memcpy(w, rdram + (v & 0x01FFFFFFu), sizeof(w));
    kh2::callOriginal(g_tracedOrig[n], rdram, ctx, runtime);
    int count = 0;
    static const int rawCap = std::getenv("KH2_TRAP_RAW") ? std::atoi(std::getenv("KH2_TRAP_RAW")) : 0;
    static int raw = 0;
    if (entry && rawCap && raw < rawCap && !tracedOwner(vm))
    {
        ++raw;
        std::printf("[raw] %08X %08X(%08X %08X %08X) -> %08X (%g)\n", vm, kTracedTraps[n], w[0], w[1], w[2],
                    rd<uint32_t>(rdram, v), double(rd<float>(rdram, v)));
        return;
    }
    if (!entry || !traced(rdram, vm, count))
        return;
    std::printf("[vm %08X] ", vm);
    std::printf("[trap] %08X %3d %08X(%08X %08X %08X) -> %08X (%g)\n", tracedOwner(vm), count, kTracedTraps[n], w[0],
                w[1], w[2], rd<uint32_t>(rdram, v), double(rd<float>(rdram, v)));
    std::fflush(stdout);
}
template <size_t N> void tracedShim(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) { traceTrap(N, rdram, ctx, runtime); }
template <size_t... I> void installTraces(PS2Runtime &runtime, std::index_sequence<I...>)
{
    static const PS2Runtime::RecompiledFunction shims[] = {&tracedShim<I>...};
    for (size_t n = 0; n < kTracedCount; ++n)
    {
        g_tracedOrig[n] = runtime.lookupFunction(kTracedTraps[n]);
        if (g_tracedOrig[n])
            runtime.replaceFunction(kTracedTraps[n], shims[n]);
    }
}

// Diagnostics (KH2_FADE_LOG=1): who starts a fade (FUN_001AD990(fade, ...)).
PS2Runtime::RecompiledFunction g_fadeStart = nullptr;
void fadeStartHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    static int n = 0;
    if (n < 400)
    {
        ++n;
        std::printf("[enemies] fade %08X started from %08X (s0 %08X)\n", getRegU32(ctx, 4), getRegU32(ctx, 31),
                    getRegU32(ctx, 16));
        std::fflush(stdout);
    }
    kh2::callOriginal(g_fadeStart, rdram, ctx, runtime);
}

void spawnUnitHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kSpawnUnit && g_hostSpawns.load(std::memory_order_relaxed) &&
        !(inRam(getRegU32(ctx, 4)) &&
          rd<int16_t>(rdram, getRegU32(ctx, 4) + kRecordSerial) == g_allowSerial.load(std::memory_order_relaxed)))
    {
        const uint32_t record = getRegU32(ctx, 4);
        const uint32_t entry = inRam(record) ? (rd<uint32_t>(rdram, record) & 0xFFFF) : 0;
        uint8_t type = 0xFF;
        const uint32_t table = rd<uint32_t>(rdram, kh2state::addr::Obj0Ptr);
        if (entry && inRam(table))
        {
            const uint32_t count = rd<uint32_t>(rdram, table + 4);
            for (uint32_t i = 0; i < count && i < 4096; ++i)
                if ((rd<uint32_t>(rdram, table + 8 + i * 0x60) & 0xFFFF) == entry)
                {
                    type = rd<uint8_t>(rdram, table + 8 + i * 0x60 + 4);
                    break;
                }
        }
        if (type == 3 || type == 4 || type == 12 || type == 21) // boss, enemy, giant boss, large enemy (as scan())
        {
            static double lastLog = -10;
            const double t = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (t - lastLog > 2.0)
            {
                lastLog = t;
                std::printf("[enemies] our game would make %04X #%d: the host's game makes the enemies\n", entry,
                            rd<int16_t>(rdram, record + kRecordSerial));
                std::fflush(stdout);
            }
            setReturnU32(ctx, 0);
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
    }
    kh2::callOriginal(g_spawnUnit, rdram, ctx, runtime);
}
size_t g_lastSentCount = SIZE_MAX, g_lastFollowCount = SIZE_MAX; // for the log

double nowSeconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// An object's status bits: (+0xABC | +0xAC0) & ~+0xAC4 (set, set for now, cleared).
constexpr uint32_t kStatus = 0xABC;
uint32_t statusBits(const uint8_t *rdram, uint32_t obj)
{
    return (rd<uint32_t>(rdram, obj + kStatus) | rd<uint32_t>(rdram, obj + kStatus + 4)) &
           ~rd<uint32_t>(rdram, obj + kStatus + 8);
}

// The survive check (enemies.h kRule*) for a party member's hit on HP.
bool survives(uint32_t status, bool finisher)
{
    if (status & kRuleNever)
        return true;
    if ((status & kRuleFinisher) && !finisher)
        return true; // (HP is gauge 0: the 0x80000 case doesn't matter here)
    return false;    // (0x800: the party may; a client's hit is the party's)
}

// Last client hit per enemy: a finisher? (for the HP of it, which follows)
struct ClientHit
{
    bool skipsRules = false, finisher = false;
    double at = -100.0;
};
std::map<int16_t, ClientHit> g_clientHits;
// A client's HP that the rules stopped short of a kill, by enemy: its hit's
// own message can come just after the HP (they are taken on two threads),
// and if that hit was a finisher, the kill goes ahead then.
struct Blocked
{
    uint32_t object = 0;
    double at = -100.0;
};
std::map<int16_t, Blocked> g_blocked;
std::mutex g_rulesMutex; // g_clientHits, g_blocked

// Guest job: obj->add_hp(amount) (negative = damage; at 0 the object dies
// the game's own way).
// finisher >= 0: a client's hit (0 or 1: was it a finisher?), under the
// game's survive rules, as the game's own hit step would have applied them
// (finisher 2: an attack type that skips them).
void postAddHp(uint32_t obj, int32_t amount, int finisher = -1, int16_t serial = 0)
{
    kh2guest::post([obj, amount, finisher, serial](const kh2guest::Env &env, uint32_t, bool first) mutable -> std::optional<kh2guest::Call> {
        if (!first)
            return std::nullopt;
        // Still a live enemy? (It may have gone since this was queued.)
        bool alive = false;
        for (const Local &e : scan(env.rdram))
            alive = alive || e.object == obj;
        if (!alive)
            return std::nullopt;
        const uint32_t vt = rd<uint32_t>(env.rdram, obj);
        if (!inRam(vt))
            return std::nullopt;
        const uint32_t fn = rd<uint32_t>(env.rdram, vt + kVtableAddHp);
        if (!fn)
            return std::nullopt;
        if (finisher >= 0 && amount < 0)
        {
            const uint32_t sheet = rd<uint32_t>(env.rdram, obj + 0x48C);
            if (inRam(sheet))
            {
                const int32_t hp = rd<int32_t>(env.rdram, sheet), floor = rd<int32_t>(env.rdram, sheet + 8);
                const uint32_t status = statusBits(env.rdram, obj);
                // (The hit's own message may have come since this was queued;
                // checked and the held-back kill noted under one lock, as the
                // message's side looks for it.)
                bool held = false;
                int32_t keep = 0;
                {
                    std::lock_guard<std::mutex> lock(g_rulesMutex);
                    if (finisher == 0 && serial)
                    {
                        const auto f = g_clientHits.find(serial);
                        if (f != g_clientHits.end() && nowSeconds() - f->second.at < 0.5)
                            finisher = f->second.skipsRules ? 2 : f->second.finisher ? 1 : 0;
                    }
                    if (hp + amount <= floor && finisher != 2 && survives(status, finisher != 0))
                    {
                        held = true;
                        keep = std::max(hp - floor - 1, 0);
                        if (serial)
                            g_blocked[serial] = {obj, nowSeconds()};
                    }
                }
                if (held)
                {
                    std::printf("[enemies] a client's hit of %d leaves %08X at %d HP (its rules %03X%s)\n", -amount,
                                obj, hp - keep, status & kRuleMask, finisher == 1 ? ", a finisher" : "");
                    std::fflush(stdout);
                    amount = -keep;
                    if (amount == 0)
                        return std::nullopt;
                }
            }
        }
        return kh2guest::Call{fn, {obj, static_cast<uint32_t>(amount), 0u, 0u}, {}};
    });
}
// Give the enemies we froze their AI back (host data gone or stale).
void thawAll(uint8_t *rdram)
{
    std::vector<uint32_t> live;
    for (const kh2state::ActorInfo &a : kh2state::actors(rdram))
        live.push_back(a.address);
    for (auto &[serial, f] : g_follow)
    {
        if (!f.frozen)
            continue;
        f.frozen = false;
        f.motion = 0xFFFF;
        bool there = false;
        for (uint32_t a : live)
            there = there || a == f.object;
        if (!there)
            continue;
        const uint32_t flags = rd<uint32_t>(rdram, f.object + kObjFlags);
        const uint32_t back = (flags & ~kNoAct) | (f.flagsBefore & kNoAct);
        std::memcpy(rdram + ((f.object + kObjFlags) & 0x01FFFFFFu), &back, 4);
    }
}

// Our copy dies: its AI back first (its own code plays the fall and the fade
// and removes the body; frozen, the body stayed), then add_hp to 0.
void killCopy(uint8_t *rdram, Follow &f, const Local &e, double now)
{
    if (f.frozen)
    {
        const uint32_t flags = rd<uint32_t>(rdram, e.object + kObjFlags);
        const uint32_t back = (flags & ~kNoAct) | (f.flagsBefore & kNoAct);
        std::memcpy(rdram + ((e.object + kObjFlags) & 0x01FFFFFFu), &back, 4);
        f.frozen = false;
    }
    f.killed = true;
    f.killedAt = now;
    g_killed[e.object] = now;
    postAddHp(e.object, -(e.hp > 0 ? e.hp : 0));
}

// A body still there a while after it died: take it away (its leave method,
// vtable +0x20, as trap_obj_leave_force does).
void removeBody(uint32_t obj)
{
    kh2guest::post([obj](const kh2guest::Env &env, uint32_t, bool first) -> std::optional<kh2guest::Call> {
        if (!first)
            return std::nullopt;
        bool live = false;
        for (const kh2state::ActorInfo &a : kh2state::actors(env.rdram))
            live = live || a.address == obj;
        if (!live)
            return std::nullopt;
        const uint32_t vt = rd<uint32_t>(env.rdram, obj);
        const uint32_t fn = inRam(vt) ? rd<uint32_t>(env.rdram, vt + 0x20) : 0;
        if (!inRam(fn))
            return std::nullopt;
        return kh2guest::Call{fn, {obj}, {}};
    });
}
} // namespace

namespace
{
uint32_t hostSpawnSeedImpl(uint8_t world, uint8_t room, bool &fresh);
// The room spawn script's step, FUN_00181DA0(this, code): code[0] is the
// op; op 2 (RandomSpawn) registers one of its code[1] groups by the game's
// random number at 0x003638D0 (x 0x10DCD, then / ((2^32 + n - 1) / n)),
// op 3 (CasualSpawn) its group when that number / 0x28F5C29 is below its
// percent (as found on the PC release by the Kingdom-Hearts-II-Coop-
// Multiplayer project, F430; the same code here). For those two ops the
// number is set from the room's shared seed and the draw's count, and the
// game's own put back after.
constexpr uint32_t kAreaOp = 0x00181DA0, kAreaRandom = 0x003638D0;
PS2Runtime::RecompiledFunction g_areaOp = nullptr;
std::atomic<bool> g_seedOn{false}, g_seedHost{false};
std::mutex g_seedMutex;
uint16_t g_seedKey = 0xFFFF;     // the room the seed below is for (world << 8 | room)
uint32_t g_seed = 0;
uint32_t g_drawSeed = 0;         // the seed the draws below were counted under (game thread)
uint32_t g_draws = 0;

uint32_t mixSeed(uint32_t seed, uint16_t key, uint32_t draw)
{
    uint32_t x = seed ^ (uint32_t(key) * 0x9E3779B1u) ^ (draw * 0x85EBCA77u);
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x | 1u;
}

void areaOpHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t code = getRegU32(ctx, 5);
    const uint16_t op = inRam(code) ? rd<uint16_t>(rdram, code) : 0xFFFF;
    if (ctx->pc != kAreaOp || (op != 2 && op != 3) || !g_seedOn.load(std::memory_order_relaxed))
    {
        kh2::callOriginal(g_areaOp, rdram, ctx, runtime);
        return;
    }
    const kh2state::State st = kh2state::read(rdram);
    const uint16_t key = uint16_t(st.now.world << 8 | st.now.room);
    uint32_t seed = 0;
    bool have = false;
    if (g_seedHost.load(std::memory_order_relaxed))
    {
        bool fresh = false;
        seed = hostSpawnSeedImpl(st.now.world, st.now.room, fresh);
        have = true;
    }
    else
    {
        std::lock_guard<std::mutex> lock(g_seedMutex);
        have = g_seedKey == key;
        seed = g_seed;
    }
    if (!have)
    {
        static int logged = 0;
        if (logged++ < 10)
        {
            std::printf("[enemies] a random spawn pick in %02X-%02X before the host's seed came: our own\n",
                        st.now.world, st.now.room);
            std::fflush(stdout);
        }
        kh2::callOriginal(g_areaOp, rdram, ctx, runtime);
        return;
    }
    if (seed != g_drawSeed)
    {
        g_drawSeed = seed; // (a new seed with each room entered: its draws count from 0)
        g_draws = 0;
    }
    const uint32_t own = rd<uint32_t>(rdram, kAreaRandom);
    const uint32_t draw = g_draws++;
    const uint32_t shared = mixSeed(seed, key, draw);
    wr<uint32_t>(rdram, kAreaRandom, shared);
    const uint32_t after = shared * 0x10DCDu; // (what the op's draw leaves there)
    if (kh2::callOriginalReturned(g_areaOp, rdram, ctx, runtime, kAreaOp) || rd<uint32_t>(rdram, kAreaRandom) == after)
        wr<uint32_t>(rdram, kAreaRandom, own);
    static int logged = 0;
    if (logged++ < 40)
    {
        // (What the op picks from it: op 2 group (after / ((2^32 + n - 1) / n)) of n,
        // op 3 the roll (after / 0x28F5C29) against its percent.)
        const uint64_t n = uint64_t(uint16_t(rd<int16_t>(rdram, code + 2)));
        const uint64_t pick = op == 2 && n ? uint64_t(after) / (((1ull << 32) + n - 1) / n) : uint64_t(after) / 0x28F5C29u;
        std::printf("[enemies] random spawn op %u in %02X-%02X, draw %u: %s %llu (of %llu) from the shared seed\n", op,
                    st.now.world, st.now.room, draw, op == 2 ? "group" : "roll", (unsigned long long)pick,
                    (unsigned long long)(op == 2 ? n : 100));
        std::fflush(stdout);
    }
}
} // namespace

uint32_t hostSpawnSeed(uint8_t world, uint8_t room, bool &fresh) { return hostSpawnSeedImpl(world, room, fresh); }

namespace
{
uint32_t hostSpawnSeedImpl(uint8_t world, uint8_t room, bool &fresh)
{
    std::lock_guard<std::mutex> lock(g_seedMutex);
    const uint16_t key = uint16_t(world << 8 | room);
    fresh = false;
    if (key != g_seedKey)
    {
        static std::mt19937 rng{std::random_device{}()};
        g_seedKey = key;
        g_seed = rng() | 1u;
        fresh = true;
    }
    return g_seed;
}
} // namespace

void onSpawnSeed(uint8_t world, uint8_t room, uint32_t seed)
{
    std::lock_guard<std::mutex> lock(g_seedMutex);
    g_seedKey = uint16_t(world << 8 | room);
    g_seed = seed;
    std::printf("[enemies] the host's spawn seed for %02X-%02X came\n", world, room);
    std::fflush(stdout);
}

void setSpawnSeeding(bool on, bool host)
{
    g_seedHost = host;
    g_seedOn = on;
    if (!on)
    {
        std::lock_guard<std::mutex> lock(g_seedMutex);
        g_seedKey = 0xFFFF;
    }
}

bool install(PS2Runtime &runtime)
{
    g_areaOp = runtime.lookupFunction(kAreaOp);
    if (!g_areaOp || !runtime.replaceFunction(kAreaOp, &areaOpHook))
    {
        std::fprintf(stderr, "[enemies] could not hook the room spawn script (0x%08X)\n", kAreaOp);
        g_areaOp = nullptr;
    }
    {
        static const PS2Runtime::RecompiledFunction hooks[3] = {&areaTest0, &areaTest1, &areaTest2};
        for (int i = 0; i < 3; ++i)
        {
            g_areaTest[i] = runtime.lookupFunction(kAreaTests[i]);
            if (!g_areaTest[i] || !runtime.replaceFunction(kAreaTests[i], hooks[i]))
            {
                std::fprintf(stderr, "[enemies] could not hook a spawn area's test (0x%08X)\n", kAreaTests[i]);
                g_areaTest[i] = nullptr;
            }
        }
    }
    g_trapActPush = runtime.lookupFunction(kTrapActPush);
    if (!g_trapActPush || !runtime.replaceFunction(kTrapActPush, &trapActPushHook))
    {
        std::fprintf(stderr, "[enemies] could not hook the scripts' action push (0x%08X)\n", kTrapActPush);
        g_trapActPush = nullptr;
    }
    g_trapGetPlayer = runtime.lookupFunction(kTrapGetPlayer);
    if (!g_trapGetPlayer || !runtime.replaceFunction(kTrapGetPlayer, &trapGetPlayerHook))
    {
        std::fprintf(stderr, "[enemies] could not hook the scripts' \"the player\" (0x%08X)\n", kTrapGetPlayer);
        g_trapGetPlayer = nullptr;
    }
    g_trapTargetSearch = runtime.lookupFunction(kTrapTargetSearch);
    if (!g_trapTargetSearch || !runtime.replaceFunction(kTrapTargetSearch, &trapTargetSearchHook))
        g_trapTargetSearch = nullptr;
    g_trapOwnTarget = runtime.lookupFunction(kTrapOwnTarget);
    if (!g_trapOwnTarget || !runtime.replaceFunction(kTrapOwnTarget, &trapOwnTargetHook))
        g_trapOwnTarget = nullptr;
    g_trapIsCulling = runtime.lookupFunction(kTrapIsCulling);
    if (!g_trapIsCulling || !runtime.replaceFunction(kTrapIsCulling, &trapIsCullingHook))
    {
        std::fprintf(stderr, "[enemies] could not hook the scripts' off-screen test (0x%08X)\n", kTrapIsCulling);
        g_trapIsCulling = nullptr;
    }
    // (KH2_KEEP_FADING=1: the stopgap from before the off-screen answer
    // above. Left out by default: an enemy kept from leaving stayed in its
    // script's "gone" state, standing there asleep for good.)
    if (const char *e = std::getenv("KH2_KEEP_FADING"); e && *e == '1')
    {
        g_trapFadeOut = runtime.lookupFunction(kTrapFadeOut);
        if (!g_trapFadeOut || !runtime.replaceFunction(kTrapFadeOut, &trapFadeOutHook))
            g_trapFadeOut = nullptr;
    }
    if (const char *e = std::getenv("KH2_TRAP_LOG"); e && *e)
    {
        g_traceSerial = std::atoi(e);
        installTraces(runtime, std::make_index_sequence<kTracedCount>());
    }
    if (const char *e = std::getenv("KH2_FADE_LOG"); e && *e == '1')
    {
        g_fadeStart = runtime.lookupFunction(0x001AD990u);
        if (g_fadeStart)
            runtime.replaceFunction(0x001AD990u, &fadeStartHook);
    }
    g_spawnUnit = runtime.lookupFunction(kSpawnUnit);
    if (!g_spawnUnit || !runtime.replaceFunction(kSpawnUnit, &spawnUnitHook))
    {
        std::fprintf(stderr, "[enemies] could not hook 0x%08X\n", kSpawnUnit);
        g_spawnUnit = nullptr;
        return false;
    }
    return true;
}

std::vector<Local> scan(const uint8_t *rdram)
{
    std::vector<Local> out;
    for (const kh2state::ActorInfo &a : kh2state::actors(rdram))
    {
        if (a.type != 3 && a.type != 4 && a.type != 12 && a.type != 21) // boss, enemy, giant boss (Twilight Thorn), large enemy (Assault Rider, Large Body)
            continue;
        const uint32_t rec = rd<uint32_t>(rdram, a.address + kObjSpawnRecord);
        const uint32_t sheet = rd<uint32_t>(rdram, a.address + kObjSheet);
        if (!inRam(rec) || !inRam(sheet))
            continue;
        Local e;
        e.object = a.address;
        e.serial = rd<int16_t>(rdram, rec + kRecordSerial);
        e.entry = static_cast<uint16_t>(a.entryId);
        std::memcpy(e.pos, a.pos, sizeof(e.pos));
        e.yaw = rd<float>(rdram, a.address + kh2state::addr::ObjDir + 12);
        e.motion = static_cast<uint16_t>(rd<uint32_t>(rdram, a.address + kh2state::addr::ObjMotionIndex));
        e.sheet = sheet;
        e.hp = rd<int32_t>(rdram, sheet);
        e.maxHp = rd<int32_t>(rdram, sheet + 4);
        e.minHp = rd<int32_t>(rdram, sheet + 8);
        const uint32_t status = statusBits(rdram, a.address);
        e.rules = uint16_t((status & kRuleMask) | ((status & 0x80000u) ? kRuleAnyChannel : 0));
        out.push_back(e);
    }
    return out;
}

kh2net::EnemyStates snapshot(const uint8_t *rdram, uint8_t world, uint8_t room, uint32_t tick)
{
    kh2net::EnemyStates s;
    s.tick = tick;
    s.world = world;
    s.room = room;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const uint16_t key = uint16_t(world << 8 | room);
        if (key != g_hostHadRoom || rd<uint32_t>(rdram, kh2state::addr::MapJumpTask))
        {
            g_hostHadRoom = key;
            g_hostHad.clear();
        }
    }
    const std::vector<Local> all = scan(rdram);
    aimAtNearest(const_cast<uint8_t *>(rdram), all);
    for (const Local &e : all)
    {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_hostHad.insert(e.serial);
        }
        if (s.enemies.size() >= kh2net::kMaxEnemies)
            break;
        kh2net::EnemyState es;
        es.serial = e.serial;
        es.entry = e.entry;
        std::memcpy(es.pos, e.pos, sizeof(es.pos));
        es.yaw = e.yaw;
        es.motion = e.motion;
        es.hp = e.hp;
        es.maxHp = e.maxHp;
        es.minHp = e.minHp;
        es.rules = e.rules;
        for (int i = 0; i < 3; ++i)
        {
            const float v = rd<float>(rdram, e.object + kObjScale + i * 4) * 64.0f + 0.5f;
            es.scale[i] = v >= 255.0f || !(v >= 0.0f) ? 255 : uint8_t(v);
        }
        es.state = uint16_t(rd<uint32_t>(rdram, e.object + kObjState));
        s.enemies.push_back(es);
    }
    if (s.enemies.size() != g_lastSentCount)
    {
        g_lastSentCount = s.enemies.size();
        std::printf("[enemies] host: %zu enemies in %02X-%02X\n", s.enemies.size(), world, room);
        std::fflush(stdout);
    }
    return s;
}

void applyDamage(const uint8_t *rdram, uint8_t world, uint8_t room, int16_t serial, int32_t amount)
{
    const kh2state::State st = kh2state::read(rdram);
    if (st.now.world != world || st.now.room != room || amount <= 0)
        return;
    for (const Local &e : scan(rdram))
        if (e.serial == serial && e.hp > 0)
        {
            std::printf("[enemies] a client hit %04X #%d for %d (hp %d)\n", e.entry, serial, amount, e.hp);
            std::fflush(stdout);
            int finisher = 0;
            {
                std::lock_guard<std::mutex> lock(g_rulesMutex);
                const auto f = g_clientHits.find(serial);
                if (f != g_clientHits.end() && nowSeconds() - f->second.at < 2.0)
                    finisher = f->second.skipsRules ? 2 : f->second.finisher ? 1 : 0;
            }
            postAddHp(e.object, -amount, finisher, serial);
            return;
        }
}

void noteClientHit(int16_t serial, bool skipsRules, bool finisher)
{
    Blocked late;
    {
        std::lock_guard<std::mutex> lock(g_rulesMutex);
        g_clientHits[serial] = {skipsRules, finisher, nowSeconds()};
        const auto b = g_blocked.find(serial);
        if (b != g_blocked.end())
        {
            if ((skipsRules || finisher) && nowSeconds() - b->second.at < 2.0)
                late = b->second;
            else if (skipsRules || finisher)
            {
                std::printf("[enemies] a client's finisher on #%d, %.2f s after a held-back kill: too late\n", serial,
                            nowSeconds() - b->second.at);
                std::fflush(stdout);
            }
            g_blocked.erase(b);
        }
    }
    if (late.object)
    {
        // The kill the rules held back a moment ago: this was its blow.
        std::printf("[enemies] a client's finisher on #%d came after its HP: the kill goes ahead\n", serial);
        std::fflush(stdout);
        postAddHp(late.object, -0x7FFFFFF, skipsRules ? 2 : 1, serial);
    }
    if (std::getenv("KH2_HIT_RULES_LOG"))
    {
        std::printf("[enemies] a client's hit on #%d:%s%s\n", serial, skipsRules ? " skips the rules" : "",
                    finisher ? " a finisher" : " (no finisher)");
        std::fflush(stdout);
    }
}

void onHostStates(const kh2net::EnemyStates &states, double now)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (states.tick < g_host.tick && now - g_hostTime < 1.0)
        return; // older than what we have
    g_host = states;
    g_hostTime = now;
}

// Host enemies our game has not made (the host walked into a trigger we did
// not): made here at the host's place, numbered as the host's, so they are
// followed like any other copy. Their files are requested first (as a
// room's spawn list does) and given a moment to load. One at a time; only
// in free play. Under g_mutex.
static void makeMissing(uint8_t *rdram, const std::vector<Local> &locals, double now)
{
    // Copies of ours the game has made again itself (we walked into the
    // trigger too): the game's own stays, ours goes.
    for (auto it = g_made.begin(); it != g_made.end(); ++it)
    {
        if (!it->second.object)
            continue;
        bool ours = false, other = false;
        for (const Local &e : locals)
            if (e.serial == it->first)
                (e.object == it->second.object ? ours : other) = true;
        if (ours && other)
        {
            std::printf("[enemies] #%d is here twice now: removing our copy\n", it->first);
            std::fflush(stdout);
            removeBody(it->second.object);
            it->second.object = 0;
        }
    }
    const kh2state::State st = kh2state::read(rdram);
    const bool freePlay = st.player.valid && st.control == 0 && !rd<uint32_t>(rdram, kh2state::addr::MapJumpTask);
    // Our player in a drive form (or one starting or ending): an entry's
    // files are not read the room's way then (its read request, group -1,
    // then a flush), which took the place of our form player's files: its
    // motion called through nothing (0x0017FE84) at once. They are read
    // into kh2formcache's batches instead, out of the game's way.
    const bool ourForm = rd<uint32_t>(rdram, 0x00351184u) != 0 ||
                         (st.player.valid && kh2partner::formBaseLook(rdram, uint16_t(st.player.entryId)) != 0);
    bool jobQueued = false;
    for (const auto &[ser, m] : g_made)
        jobQueued = jobQueued || (m.posted && !m.object && now - m.postedAt < 3.0);
    for (const kh2net::EnemyState &h : g_host.enemies)
    {
        if (h.hp <= 0)
            continue;
        bool have = false;
        for (const Local &e : locals)
            have = have || (e.serial == h.serial && e.entry == h.entry && !g_old.count(e.object));
        if (have)
            continue;
        Made &m = g_made[h.serial];
        if (m.posted && (m.object || now - m.postedAt < 3.0))
            continue; // made (and gone since: it died here), or being made
        if (m.posted && !m.object)
            m.posted = false; // the last try made nothing: again
        // Our own spawn record of it (the same room programs as the host's):
        // made from it the game's own way, at once, a scene playing or not,
        // several in a row. Not with our player in a form (below).
        {
            uint32_t group = 0;
            if (!ourForm && st.player.valid && !rd<uint32_t>(rdram, kh2state::addr::MapJumpTask) &&
                findRecord(rdram, h.serial, h.entry, group))
            {
                m.posted = true;
                m.postedAt = now;
                const int16_t serial = h.serial;
                const uint16_t entry = h.entry;
                const uint16_t room = g_followRoom;
                std::printf("[enemies] the host's %04X #%d: made here from our room's spawn record\n", entry, serial);
                std::fflush(stdout);
                makeNative(serial, entry, h.pos, room, [serial, entry, room](uint32_t obj) {
                    std::printf("[enemies] made %04X #%d -> %08X\n", entry, serial, obj);
                    std::fflush(stdout);
                    std::lock_guard<std::mutex> lock(g_mutex);
                    if (g_followRoom != room)
                        return;
                    auto it = g_made.find(serial);
                    if (it != g_made.end())
                        it->second.object = obj;
                });
                continue;
            }
        }
        auto pre = g_preloaded.find(h.entry);
        // (Not while our player is not there yet (a room loading): whether
        // it is in a form is not known then, and the read would only run
        // once it is there anyway.)
        if (pre == g_preloaded.end() && !st.player.valid)
            continue;
        if (ourForm && (pre == g_preloaded.end() || g_cached.count(h.entry)))
        {
            // (kh2formcache's batch: Ready once its files are in.)
            const kh2formcache::Look look = kh2formcache::want(rdram, h.entry);
            if (!g_cached.count(h.entry))
            {
                g_cached.insert(h.entry);
                std::printf("[enemies] %04X's files read into our cache (our player is in a form)\n", h.entry);
                std::fflush(stdout);
            }
            if (look != kh2formcache::Look::Ready || !freePlay || jobQueued)
                continue;
            if (pre == g_preloaded.end())
                pre = g_preloaded.emplace(h.entry, now - 10.0).first;
        }
        else if (pre == g_preloaded.end())
        {
            g_preloaded[h.entry] = now;
            std::printf("[enemies] %04X's files read the room's way (our player %04X, control %u)\n", h.entry,
                        unsigned(st.player.entryId), st.control);
            std::fflush(stdout);
            kh2puppets::requestPreload(h.entry);
            continue;
        }
        if (now - pre->second < 1.5 || !freePlay || jobQueued)
            continue;
        m.posted = true;
        m.postedAt = now;
        jobQueued = true;
        const int16_t serial = h.serial;
        const uint16_t entry = h.entry;
        const uint16_t room = g_followRoom;
        std::printf("[enemies] the host's %04X #%d is not in our game: making it\n", entry, serial);
        std::fflush(stdout);
        kh2puppets::spawnAt(
            entry, h.pos, h.yaw,
            [serial, entry, room](uint32_t obj) {
                std::printf("[enemies] made %04X #%d -> %08X\n", entry, serial, obj);
                std::fflush(stdout);
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_followRoom != room)
                    return;
                auto it = g_made.find(serial);
                if (it != g_made.end())
                    it->second.object = obj;
            },
            serial,
            [room](const uint8_t *ram) {
                const kh2state::State now = kh2state::read(ram);
                return uint16_t(now.now.world << 8 | now.now.room) == room && now.control == 0;
            });
        break;
    }
}

std::vector<Damage> clientTick(uint8_t *rdram, uint8_t world, uint8_t room, double now)
{
    std::vector<Damage> damage;
    std::vector<kh2puppets::Override> overrides;
    std::lock_guard<std::mutex> lock(g_mutex);
    const uint16_t key = uint16_t(world << 8 | room);
    // (A map jump into the same room (a mission's start, a battle joined) is
    // a new room too: its objects are made anew, our spawn list runs again.
    // Taken for the same room, the mission's group was left to the host to
    // make and made here as copies, which our mission did not count: it
    // never ended.)
    // (Taken when the jump's load is over, at control: the old room's
    // objects are gone then and the new ones made.)
    static bool wasJumping = false;
    const bool jumping = rd<uint32_t>(rdram, kh2state::addr::MapJumpTask) != 0;
    const bool reloaded = wasJumping && !jumping;
    wasJumping = jumping;
    if (key != g_followRoom || reloaded)
    {
        g_follow.clear();
        g_killed.clear();
        g_hostSeen.clear();
        g_absent.clear();
        g_old.clear();
        g_made.clear();
        g_preloaded.clear();
        g_cached.clear();
        g_followRoom = key;
        g_sharedSince = -1;
    }
    const bool fresh = g_hostTime >= 0 && now - g_hostTime < 1.0 && g_host.world == world && g_host.room == room;
    if (fresh && g_sharedSince < 0)
        g_sharedSince = now; // both of us in this room from now
    g_hostSpawns = fresh && g_sharedSince >= 0 && now - g_sharedSince > 3.0;
    if (!fresh)
    {
        if (g_lastFollowCount != 0 && g_lastFollowCount != SIZE_MAX)
        {
            std::printf("[enemies] client: no current enemy data from the host (%s)\n",
                        g_hostTime < 0 ? "none yet" : "stale or another room");
            std::fflush(stdout);
        }
        g_lastFollowCount = 0;
        thawAll(rdram);
        kh2puppets::setOverrides({});
        return damage;
    }
    const std::vector<Local> locals = scan(rdram);
    for (auto it = g_old.begin(); it != g_old.end();)
    {
        bool here = false;
        for (const Local &e : locals)
            here = here || e.object == *it;
        it = here ? std::next(it) : g_old.erase(it); // (gone: its place can be a new object's)
    }
    for (const auto &[serial, entry] : g_hostSeen)
    {
        bool there = false;
        for (const kh2net::EnemyState &x : g_host.enemies)
            there = there || x.serial == serial;
        if (!there)
            g_absent.insert(serial);
    }
    for (const kh2net::EnemyState &x : g_host.enemies)
    {
        if (x.hp > 0 && g_absent.erase(x.serial))
        {
            // Back on the host after it had gone: the next wave's. What we
            // have of that serial is the last one's; its body goes now and
            // the new one is made (makeMissing) or followed anew.
            std::printf("[enemies] the host's %04X #%d is a new one (the serial came back)\n", x.entry, x.serial);
            std::fflush(stdout);
            g_made.erase(x.serial);
            for (const Local &e : locals)
                if (e.serial == x.serial && !g_old.count(e.object))
                {
                    auto f = g_follow.find(e.serial);
                    if (f != g_follow.end() && f->second.object == e.object && !f->second.killed)
                        continue; // (alive here: ours is the new one, as the game made it again)
                    g_old.insert(e.object);
                    removeBody(e.object);
                }
            if (auto f = g_follow.find(x.serial); f != g_follow.end() && g_old.count(f->second.object))
                g_follow.erase(f);
        }
        g_hostSeen[x.serial] = x.entry;
    }
    makeMissing(rdram, locals, now);
    makeMissing(rdram, locals, now);
    for (const Local &e : locals)
    {
        if (g_old.count(e.object))
            continue; // (an earlier enemy of its serial: gone already)
        const kh2net::EnemyState *h = nullptr;
        for (const kh2net::EnemyState &x : g_host.enemies)
            if (x.serial == e.serial && x.entry == e.entry)
                h = &x;
        Follow &f = g_follow[e.serial];
        if (f.object != e.object)
        {
            // Another object with this serial (our game made its own after
            // our copy went): nothing of the old one's record applies. Kept,
            // "killed" stopped the game's own new one dying with the host's.
            f = Follow{};
            f.object = e.object;
            f.entry = e.entry;
            f.firstSeen = now;
            if (auto k = g_killed.find(e.object); k != g_killed.end() && now - k->second < 10.0)
            {
                f.killed = true; // (two of one serial for a moment: ours dying, the game's own)
                f.killedAt = k->second;
            }
        }
        if (!h)
        {
            // Gone on the host (dead and removed) after we had seen it there.
            // add_hp ending at 0 runs BTLOBJ::dead, also for an amount of 0
            // (our copy can already be at 0 without having died).
            auto seen = g_hostSeen.find(e.serial);
            const bool hostHadIt = seen != g_hostSeen.end() && seen->second == e.entry;
            if ((f.placed || hostHadIt) && !f.killed)
            {
                std::printf("[enemies] %04X #%d is gone on the host\n", e.entry, e.serial);
                std::fflush(stdout);
                killCopy(rdram, f, e, now);
            }
            else if (!f.placed && !hostHadIt && !f.killed && f.firstSeen >= 0 && now - f.firstSeen > 1.0 &&
                     now - g_sharedSince > 3.0 && now - f.firstSeen <= 12.0)
            {
                // Ours alone (our game made it before the host's led here):
                // the host is asked to make it too, and it stays.
                if (now - f.askedHost > 2.0)
                {
                    f.askedHost = now;
                    g_requests.push_back({e.serial, e.entry});
                    std::printf("[enemies] %04X #%d is ours alone: asking the host's game to make it\n", e.entry, e.serial);
                    std::fflush(stdout);
                }
            }
            else if (!f.placed && !hostHadIt && !f.killed && f.firstSeen >= 0 && now - f.firstSeen > 12.0 &&
                     now - g_sharedSince > 6.0) // (the host's game could not make it)
            {
                // Our game made it (we set off a wave, or our own wave program
                // went on to the next one) and the host's game has not: in the
                // host's room the host's enemies are the only ones. It dies the
                // game's way, so a wave fight our game started (and its walls)
                // still ends; the host's waves arrive as copies (makeMissing).
                std::printf("[enemies] %04X #%d is not in the host's game; taking it away\n", e.entry, e.serial);
                std::fflush(stdout);
                killCopy(rdram, f, e, now);
            }
            else if (f.killed && !f.removed && now - f.killedAt > 5.0)
            {
                f.removed = true;
                std::printf("[enemies] %04X #%d: its body is still here; removing it\n", e.entry, e.serial);
                std::fflush(stdout);
                removeBody(e.object);
            }
            continue;
        }
        // Damage our player did to our copy since we last looked.
        if (!f.killed && f.expectedHp >= 0 && e.hp < f.expectedHp) // (our kill's own add_hp is no hit)
        {
            damage.push_back(Damage{e.serial, f.expectedHp - e.hp});
            std::printf("[enemies] hit %04X #%d for %d (motion %u)\n", e.entry, e.serial, f.expectedHp - e.hp,
                        e.motion);
            std::fflush(stdout);
            // The hit's reaction (flinch, knock-back) is our copy's own, made
            // by the game's damage code: give it time before the host's
            // motion is put back.
            f.holdUntil = now + 0.6;
            f.holding = true;
        }
        if (f.ownKill && !f.killed)
        {
            // Our blow killed it (its damage went to the host above): it dies
            // here of it, its own way; the host's goes when that damage lands.
            f.frozen = false;
            f.killed = true;
            f.killedAt = now;
            g_killed[e.object] = now;
            std::printf("[enemies] %04X #%d: our blow killed it\n", e.entry, e.serial);
            std::fflush(stdout);
        }
        if (f.killed)
        {
            // Dying its own way: the host's HP, place and motion no longer apply.
            if (!f.removed && now - f.killedAt > 5.0)
            {
                f.removed = true;
                std::printf("[enemies] %04X #%d: its body is still here; removing it\n", e.entry, e.serial);
                std::fflush(stdout);
                removeBody(e.object);
            }
            continue;
        }
        int32_t hp = e.hp;
        if (h->hp <= 0)
        {
            // Dead on the host: the blow that killed it comes as its own event
            // (onHostKill) and our copy dies of it. Without one by now (a death
            // that was no hit), it just dies.
            if (!f.killed && f.hostDeadAt < 0)
                f.hostDeadAt = now;
            if (!f.killed && now - f.hostDeadAt > 0.4)
            {
                std::printf("[enemies] %04X #%d died on the host\n", e.entry, e.serial);
                std::fflush(stdout);
                killCopy(rdram, f, e, now); // dies the game's way
            }
            else if (!f.removed && now - f.killedAt > 5.0)
            {
                f.removed = true;
                std::printf("[enemies] %04X #%d: its body is still here; removing it\n", e.entry, e.serial);
                std::fflush(stdout);
                removeBody(e.object);
            }
        }
        else
        {
            // The host's HP, also when it is higher: its enemies can have
            // more (scaling.h), and a copy with fewer would die here first.
            if (h->maxHp > 0 && h->maxHp != e.maxHp)
                std::memcpy(rdram + ((e.sheet + 4) & 0x01FFFFFFu), &h->maxHp, 4);
            // And its floor: a boss's script on the host raises it before a
            // move it must live to make; ours does not run (it follows), and
            // our blow killed our copy while the host's lived on.
            if (h->minHp >= 0 && h->minHp < h->maxHp && h->minHp != e.minHp)
            {
                std::memcpy(rdram + ((e.sheet + 8) & 0x01FFFFFFu), &h->minHp, 4);
                std::printf("[enemies] %04X #%d: the host's HP floor %d\n", e.entry, e.serial, h->minHp);
                std::fflush(stdout);
            }
            // And its survive rules (enemies.h), for the same reason: our
            // hits on our copy then take the HP the host's would.
            if (h->rules != e.rules)
            {
                const uint32_t bits = kRuleMask | 0x80000u;
                const uint32_t want = (h->rules & kRuleMask) | ((h->rules & kRuleAnyChannel) ? 0x80000u : 0);
                uint32_t w[3];
                std::memcpy(w, rdram + ((e.object + kStatus) & 0x01FFFFFFu), sizeof(w));
                w[0] = (w[0] & ~bits) | want;
                w[1] &= ~bits;
                w[2] &= ~bits;
                std::memcpy(rdram + ((e.object + kStatus) & 0x01FFFFFFu), w, sizeof(w));
                std::printf("[enemies] %04X #%d: the host's survive rules %03X\n", e.entry, e.serial, h->rules);
                std::fflush(stdout);
            }
            if (h->hp != hp)
            {
                std::memcpy(rdram + (e.sheet & 0x01FFFFFFu), &h->hp, 4);
                hp = h->hp;
            }
        }
        f.expectedHp = hp;
        // Position: ease toward the host's (20 updates a second; smooth the steps).
        if (!f.placed)
        {
            std::memcpy(f.shown, h->pos, sizeof(f.shown));
            f.yaw = h->yaw;
            f.placed = true;
        }
        else
        {
            for (int i = 0; i < 3; ++i)
                f.shown[i] += (h->pos[i] - f.shown[i]) * 0.35f;
            float dy = std::remainder(h->yaw - f.yaw, 6.2831853f);
            f.yaw += dy * 0.35f;
        }
        if (hp > 0)
        {
            kh2puppets::Override o;
            o.object = e.object;
            std::memcpy(o.pos, f.shown, sizeof(o.pos));
            o.yaw = f.yaw;
            overrides.push_back(o);
            // A new copy first plays its own way in (a Shadow rising out of the
            // floor is its own routine: frozen at once, it stayed flat).
            // (No longer: what that routine does to it, its scale and state,
            // comes from the host with its motion, below. Waiting out the
            // routine left copies flat whenever it took longer than the
            // wait, as in a mission's opening.)
            static const double spawnGrace = [] {
                const char *e = std::getenv("KH2_ENEMY_SPAWN_GRACE");
                const double v = e ? std::atof(e) : 0.0;
                return v >= 0.0 && v < 30.0 ? v : 0.0;
            }();
            if (puppetEnemies() && f.firstSeen >= 0 && now - f.firstSeen < spawnGrace)
                continue; // (the override above is already in the list)
            if (puppetEnemies())
            {
                // Its AI off; it does what the host's does.
                const uint32_t flags = rd<uint32_t>(rdram, e.object + kObjFlags);
                if (!f.frozen)
                {
                    f.frozen = true;
                    f.flagsBefore = flags;
                }
                if (!(flags & kNoAct))
                {
                    const uint32_t v = flags | kNoAct;
                    std::memcpy(rdram + ((e.object + kObjFlags) & 0x01FFFFFFu), &v, 4);
                }
                // What the host's script has made of it (kObjScale, kObjState).
                for (int i = 0; i < 3; ++i)
                    if (h->scale[i] != 255)
                    {
                        const float want = h->scale[i] / 64.0f;
                        const float have = rd<float>(rdram, e.object + kObjScale + i * 4);
                        if (std::fabs(have - want) > 0.009f) // (a 64th is the wire's step)
                            wr<float>(rdram, e.object + kObjScale + i * 4, want);
                    }
                {
                    const uint32_t state = rd<uint32_t>(rdram, e.object + kObjState);
                    if (uint16_t(state) != h->state)
                        wr<uint32_t>(rdram, e.object + kObjState, (state & 0xFFFF0000u) | h->state);
                }
                ++f.sinceMotion;
                if (now < f.holdUntil)
                    continue; // (the override above is already in the list)
                if (f.holding)
                {
                    f.holding = false;
                    f.motion = 0xFFFF; // back to the host's motion
                }
                if (h->motion != f.motion || (e.motion != h->motion && f.sinceMotion > 20))
                {
                    f.motion = h->motion;
                    f.sinceMotion = 0;
                    kh2puppets::postMotion(e.object, h->motion, 4.0f);
                }
            }
        }
    }
    if (overrides.size() != g_lastFollowCount)
    {
        g_lastFollowCount = overrides.size();
        std::printf("[enemies] client: following %zu of the host's %zu enemies\n", overrides.size(),
                    g_host.enemies.size());
        std::fflush(stdout);
    }
    kh2puppets::setOverrides(overrides);
    return damage;
}

bool onHostKill(uint8_t *rdram, uint8_t world, uint8_t room, int16_t serial, uint16_t entry, const kh2hits::Hit &hit,
                uint32_t attacker, double now)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (uint16_t(world << 8 | room) != g_followRoom)
        return false;
    auto it = g_follow.find(serial);
    if (it == g_follow.end() || it->second.killed || it->second.entry != entry || !it->second.object)
        return false;
    Follow &f = it->second;
    bool live = false;
    int32_t hp = 0;
    for (const Local &e : scan(rdram))
        if (e.object == f.object)
        {
            live = true;
            hp = e.hp;
        }
    if (!live || hp <= 0)
        return false;
    // Its AI back (its own code plays the death and takes the body away),
    // then the host's blow, with all its HP.
    if (f.frozen)
    {
        const uint32_t flags = rd<uint32_t>(rdram, f.object + kObjFlags);
        const uint32_t back = (flags & ~kNoAct) | (f.flagsBefore & kNoAct);
        std::memcpy(rdram + ((f.object + kObjFlags) & 0x01FFFFFFu), &back, 4);
        f.frozen = false;
    }
    f.killed = true;
    f.killedAt = now;
    g_killed[f.object] = now;
    std::printf("[enemies] %04X #%d was killed on the host: our copy takes the blow (%d HP)\n", entry, serial, hp);
    std::fflush(stdout);
    kh2hits::replay(f.object, attacker, hit.damage, hit.param, true);
    return true;
}

void onOwnKill(uint32_t object)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto &[serial, f] : g_follow)
        if (f.object == object && !f.killed)
            f.ownKill = true;
}

void testKill(const uint8_t *rdram, int count)
{
    int n = 0;
    for (const Local &e : scan(rdram))
        if (count <= 0 || n++ < count)
            postAddHp(e.object, -0x7FFFFFF, 2);
}

bool followed(uint32_t object, int16_t &serial, uint16_t &entry)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const auto &[ser, f] : g_follow)
        if (f.object == object && f.placed && !f.killed)
        {
            serial = ser;
            entry = f.entry;
            return true;
        }
    return false;
}

void reset()
{
    g_hostSpawns = false;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const auto &[serial, f] : g_follow)
        if (f.frozen)
            g_thaw.emplace_back(f.object, f.flagsBefore);
    g_host = {};
    g_hostTime = -1;
    g_follow.clear();
    g_killed.clear();
    g_hostSeen.clear();
    g_absent.clear();
    g_old.clear();
    g_made.clear();
    g_preloaded.clear();
    g_cached.clear();
    g_followRoom = 0xFFFF;
    g_sharedSince = -1;
    kh2puppets::setOverrides({});
}

std::vector<uint8_t> encodeDamage(uint8_t world, uint8_t room, const Damage &d)
{
    std::vector<uint8_t> out;
    kh2net::ByteWriter w(out);
    w.u8(world);
    w.u8(room);
    w.u16(static_cast<uint16_t>(d.serial));
    w.i32(d.amount);
    return out;
}

bool decodeDamage(const std::vector<uint8_t> &data, uint8_t &world, uint8_t &room, Damage &d)
{
    kh2net::ByteReader r(data.data(), data.size());
    world = r.u8();
    room = r.u8();
    d.serial = static_cast<int16_t>(r.u16());
    d.amount = r.i32();
    return r.ok();
}
void thawAfterSession(uint8_t *rdram)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_thaw.empty())
        return;
    std::vector<uint32_t> live;
    for (const kh2state::ActorInfo &a : kh2state::actors(rdram))
        live.push_back(a.address);
    for (const auto &[obj, before] : g_thaw)
    {
        bool there = false;
        for (uint32_t a : live)
            there = there || a == obj;
        if (!there)
            continue;
        const uint32_t flags = rd<uint32_t>(rdram, obj + kObjFlags);
        const uint32_t back = (flags & ~kNoAct) | (before & kNoAct);
        std::memcpy(rdram + ((obj + kObjFlags) & 0x01FFFFFFu), &back, 4);
    }
    g_thaw.clear();
}
void setOtherPlayers(const std::vector<std::array<float, 3>> &places, const std::vector<uint32_t> &avatars)
{
    std::lock_guard<std::mutex> lock(g_othersMutex);
    g_others = places;
    g_otherObjects = avatars;
    g_otherObjects.resize(places.size(), 0);
    // (KH2_NO_NEAREST=1, tests: enemies as before the nearest-player changes: "the player" is ours for all of them.)
    static const bool off = std::getenv("KH2_NO_NEAREST") != nullptr;
    g_anyOthers = !places.empty() && !off;
}
std::vector<Request> takeRequests()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<Request> out;
    out.swap(g_requests);
    return out;
}

void onSpawnRequest(const uint8_t *rdram, uint8_t world, uint8_t room, int16_t serial, uint16_t entry)
{
    const kh2state::State st = kh2state::read(rdram);
    if (st.now.world != world || st.now.room != room)
        return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_hostHad.count(serial))
            return; // (ours had it: it is here, or it died here)
    }
    uint32_t group = 0;
    const uint32_t record = findRecord(rdram, serial, entry, group);
    if (!record)
    {
        std::printf("[enemies] a client's %04X #%d is not in our room's spawn data\n", entry, serial);
        std::fflush(stdout);
        return;
    }
    float pos[3];
    std::memcpy(pos, rdram + ((record + 4) & 0x01FFFFFFu), sizeof(pos));
    std::printf("[enemies] a client has %04X #%d and we do not: our game makes it too\n", entry, serial);
    std::fflush(stdout);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_hostHad.insert(serial);
    }
    makeNative(serial, entry, pos, uint16_t(world << 8 | room), [serial, entry](uint32_t obj) {
        std::printf("[enemies] made %04X #%d -> %08X\n", entry, serial, obj);
        std::fflush(stdout);
    });
}
} // namespace kh2enemies
