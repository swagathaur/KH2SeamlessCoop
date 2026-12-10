#include "avatars.h"

#include "downed.h"
#include "roomsync.h"
#include "mission.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <memory>
#include <mutex>
#include <chrono>

#include "formcache.h"
#include "game_state.h"
#include "puppets.h"
#include "guest_call.h"
#include "hle_call.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include <atomic>

namespace kh2avatars
{
namespace
{
constexpr uint32_t kNoAct = 0x200000u;
constexpr uint32_t kObjFlags = 0x10C, kObjSheet = 0x48C;
constexpr uint32_t kSheetBase = 0x01E4E000u, kSheetSize = 0x268, kMaxAvatars = 3;
constexpr uint32_t kEntrySize = 0x60, kEntryLook = 0x08;
constexpr uint32_t kFriendTable = 0x01C60528; // YS::FRIEND::Get(i): the party members' objects
constexpr uint32_t kObjModelData = 0x7AC; // 0 until the model's files are in
constexpr uint32_t kObjModel = 0x670, kModelParts = 0x104, kWeaponOwner = 0x570;
// The game's pointers to its player that a new player object takes over.
// (0x00341708 and 0x01C5FF8C too: a new avatar took them over, nothing gave
// them back, and our next drive changed the avatar's form data instead.)
constexpr uint32_t kPlayerRefs[] = {0x00341708, 0x00348638, 0x00348754, 0x0034ED04, 0x00352400, 0x01C5FF10,
                                    0x01C5FF8C, 0x01C60018, 0x01C60024, 0x01C6C9AC, kh2state::addr::PlayerPtr};

constexpr uint32_t kHud = 0x003485EC;

void removeAvatar(uint8_t *rdram, uint32_t obj);

struct State
{
    uint32_t object = 0;
    uint16_t entry = 0;      // the look it was made in
    bool pending = false;    // spawn job queued
    uint32_t askSerial = 0;  // (which asking: an earlier one's answer is not this one's)
    uint16_t weapon = 0;     // the Keyblade entry it was made with in place of ours (0: ours)
    bool weaponOff = false;  // (this room: no room for their Keyblade's files; ours)
    bool prepared = false;   // action off, own sheet
    uint32_t sheet = 0;
    uint16_t motion = 0xFFFF;
    int sinceMotion = 0;
    uint32_t gen = 0;
    double castUntil = 0;
    uint32_t proxy = 0;      // the party member holding their place (hidden)
    int32_t writtenHp = -1, writtenMp = -1; // what we last put in the sheet
    double quietUntil = 0;   // no heals read until then (an avatar made or gone: the slot is set anew)
    double madeAt = 0;       // when it was made (prepared)
    bool plainLook = false;  // their form's look did not load here: their own look instead (a while)
    double plainSince = 0;   // (their form tried again 20 s after)
    bool hiddenForCut = false; // hidden while a cutscene plays
    uint32_t parked = 0;       // its old avatar, hidden, torn down once we revert (we were in a form)
    uint32_t baseKept = 0;     // their base-look avatar, hidden while they wear a form
    uint16_t baseEntry = 0;
    int64_t spawnAskedMs = -100000; // when its making was asked (ms)
    uint32_t waitLoggedRoom = 0xFFFFFFFFu; // (its wait logged in this room)
    double noPlaceSince = -1;              // settled here with no party place since then
    bool placeAsked = false;               // (this room: its place holder was asked for)
    uint32_t placeSentOff = 0;             // (the one sent off for a scene: once)
};
std::mutex g_mutex; // g_states (spawn callbacks run on the EE thread)
std::map<uint8_t, State> g_states;
uint32_t g_gen = 0;
uint16_t g_room = 0xFFFF;
double g_roomSince = 0;
uint32_t g_ourPlayer = 0;
std::atomic<uint32_t> g_ourPlayerShared{0};
constexpr uint32_t kAvatarObjSlots = 12;
std::atomic<uint32_t> g_avatarObjs[kAvatarObjSlots] = {}; // for the EE-side hooks (also those put aside)
std::atomic<int64_t> g_avatarMadeAt{-100000}; // an avatar was being made (ms)
bool g_heldDrive = false;                      // our Drive greyed for it
std::atomic<bool> g_avatarPending{false}; // an avatar's spawn job is under way

// YS::PLAYER::_OVR_control (0x00178888): a player's per-frame command menu
// update (the command object at +0xB3C, which every player object points
// at: there is one). An avatar ran it too, and our button presses went
// through the command menu twice.
constexpr uint32_t kPlayerControl = 0x00178888;
PS2Runtime::RecompiledFunction g_control = nullptr;
void controlHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t obj = getRegU32(ctx, 4);
    for (const auto &a : g_avatarObjs)
        if (obj && a.load(std::memory_order_relaxed) == obj && ctx->pc == kPlayerControl)
        {
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
    kh2::callOriginal(g_control, rdram, ctx, runtime);
}

// A player-class object's teardown (0x00178280, the vtable's; other classes'
// tail-jump to it) clears the game's player pointer (0x0034E948) and runs
// FUN_001781E8: resets for the player (the battle state among them) and the
// release of its command object (+0xB3C: for an avatar, the one shared
// PLAYER_COMMAND). An avatar going (a new look, a cutscene) took our player
// and the fight's state with it. An avatar's goes straight to the base
// object's teardown (0x00175928).
constexpr uint32_t kPlayerTeardown = 0x00178280, kObjTeardown = 0x00175928;
PS2Runtime::RecompiledFunction g_teardown = nullptr;
std::atomic<uint32_t> g_leaving[4] = {}; // avatars removeAvatar sent off (no longer in g_avatarObjs)
std::atomic<uint32_t> g_leavingNext{0};
std::atomic<uint32_t> g_torn[8] = {}; // avatars torn down (by the game or us): not to be sent off again
std::atomic<int64_t> g_tornAt[8] = {};  // when (ms): an address is only theirs for a moment (memory is reused)
std::atomic<uint32_t> g_tornNext{0};
std::atomic<int64_t> g_leavingAt[4] = {};
std::atomic<int64_t> g_avatarTornAt{-1000}; // (ms) an avatar's teardown: its releases follow at once
int64_t nowMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
// Was `obj` an avatar that left (or is leaving) within the last two seconds?
bool justLeft(uint32_t obj)
{
    const int64_t t = nowMs();
    for (int i = 0; i < 8; ++i)
        if (obj && g_torn[i].load() == obj && t - g_tornAt[i].load() < 2000)
            return true;
    for (int i = 0; i < 4; ++i)
        if (obj && g_leaving[i].load() == obj && t - g_leavingAt[i].load() < 2000)
            return true;
    return false;
}
// Out of the game's lists of players (0x01D48DA0, and the one it moves
// leaving players to, 0x01D48DA8: head, tail; next at +0x8B4). An avatar
// is no player of this game: in the list, a drive check saw a player in a
// form (an avatar in theirs) and Drive was greyed out; and the player
// teardown we skip would have taken it out (an event start walked the list
// into a freed avatar).
bool unlinkPlayer(uint8_t *rdram, uint32_t obj)
{
    bool found = false;
    for (uint32_t list : {0x01D48DA0u, 0x01D48DA8u})
    {
        uint32_t prev = 0, cur = 0;
        std::memcpy(&cur, rdram + list, 4);
        for (int guard = 0; cur && guard < 64; ++guard)
        {
            uint32_t next = 0;
            std::memcpy(&next, rdram + ((cur + 0x8B4) & 0x01FFFFFFu), 4);
            if (cur == obj)
            {
                if (prev)
                    std::memcpy(rdram + ((prev + 0x8B4) & 0x01FFFFFFu), &next, 4);
                else
                    std::memcpy(rdram + list, &next, 4);
                uint32_t tail = 0;
                std::memcpy(&tail, rdram + list + 4, 4);
                if (tail == obj)
                    std::memcpy(rdram + list + 4, &prev, 4);
                // (Its own next is left as it is: the game may be walking
                // the list as it kills objects (a cutscene's start kills
                // the players: ours too, to remake it with the event's
                // files). A next of 0 here ended that walk at the avatar,
                // our player lived on with its motion file refilled under
                // it, and crashed at 0x0017FE84.)
                found = true;
                break;
            }
            prev = cur;
            cur = next;
        }
    }
    return found;
}

uint32_t rd0(const uint8_t *rdram, uint32_t a)
{
    uint32_t v;
    std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4);
    return v;
}
void teardownHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t obj = getRegU32(ctx, 4);
    // (KH2_WATCH_HELD=1, tests: every store to our old player's +0x8C from its teardown on, as [write-watch] lines.)
    if (std::getenv("KH2_WATCH_HELD") && obj && obj == g_ourPlayerShared.load() && ctx->pc == kPlayerTeardown && getRegU32(ctx, 31) == 0x001B6818u)
    {
        g_ps2WriteWatchBegin = (obj + 0x8C) & 0x01FFFFFFu;
        g_ps2WriteWatchEnd = g_ps2WriteWatchBegin + 4;
        std::printf("[watch] our old player %08X's +8C (%08X) is watched\n", obj, rd0(rdram, obj + 0x8C));
        std::fflush(stdout);
    }
    if (std::getenv("KH2_LEAVE_LOG"))
    {
        uint32_t w[4] = {}, fl[2] = {}, st = 0;
        if (obj >= 0x00100000u && obj < 0x02000000u)
        {
            std::memcpy(w, rdram + ((obj + 0x80) & 0x01FFFFFFu), 16);
            std::memcpy(fl, rdram + ((obj + 0x108) & 0x01FFFFFFu), 8);
            std::memcpy(&st, rdram + ((obj + 0x7F8) & 0x01FFFFFFu), 4);
        }
        std::printf("[avatars] the player teardown: object %08X pc %08X ra %08X (leaving now %08X, ours %08X) +80 %08X +8c %08X "
                    "flags %08X %08X state %08X\n",
                    obj, ctx->pc, getRegU32(ctx, 31), kh2puppets::leavingNow(), g_ourPlayerShared.load(), w[0], w[3], fl[0],
                    fl[1], st);
        std::fflush(stdout);
    }
    bool avatar = false;
    for (const auto &a : g_avatarObjs)
        avatar = avatar || (obj && a.load(std::memory_order_relaxed) == obj);
    for (int i = 0; i < 4; ++i)
        avatar = avatar || (obj && g_leaving[i].load() == obj && nowMs() - g_leavingAt[i].load() < 5000);
    // (And the one our removal job is making leave this very call, however
    // long ago it was asked: asked more than those 5 s before its job ran,
    // an avatar was torn down as THE player. That clears every player
    // pointer and the player's camera and lock-on state: ours. Our own
    // character was gone, or could do nothing but turn the camera.)
    const bool known = avatar;
    avatar = avatar || (obj && kh2puppets::leavingNow() == obj);
    if (avatar && !known)
    {
        std::printf("[avatars] %08X leaves by our removal, asked a while ago: an avatar still\n", obj);
        std::fflush(stdout);
    }
    // (Never our own player: a new object at an avatar's old address is not
    // the avatar. Our drive tearing down our player that way skipped its
    // own teardown, and our form player's motion called through nothing.)
    if (obj && obj == g_ourPlayerShared.load(std::memory_order_relaxed))
        avatar = false;
    if (!avatar && ctx->pc == kPlayerTeardown && obj && obj != g_ourPlayerShared.load(std::memory_order_relaxed))
    {
        std::printf("[avatars] a player object that is neither ours (%08X) nor a known avatar is torn down as the player: "
                    "%08X (from %08X)\n",
                    g_ourPlayerShared.load(std::memory_order_relaxed), obj, getRegU32(ctx, 31));
        std::fflush(stdout);
    }
    if (avatar && ctx->pc == kPlayerTeardown)
    {
        {
            const uint32_t i = g_tornNext.fetch_add(1) % 8;
            g_tornAt[i].store(nowMs());
            g_torn[i].store(obj);
        }
        std::printf("[avatars] %08X is torn down as an object (not as the player)\n", obj);
        std::fflush(stdout);
        unlinkPlayer(rdram, obj);
        // What it holds lets go of it here, and leaves: its Keyblade is an
        // object of its own, in hand (held, +0x570) in a fight, and it
        // outlived the avatar. Each frame the game updates a held object
        // only after its holder (FUN_001B9670), going round until all are
        // done: held by an object that is gone, the Keyblade was never done
        // and the game stayed in that frame for good (the picture frozen,
        // the music going on: a friend reverting from a form in a fight).
        {
            constexpr uint32_t kAllObjects = 0x01D48DA0, kAllNext = 0x8B4, kHolderPose = 0x60C, kOwnPose = 0x80C;
            constexpr uint32_t kWeaponOwner = 0x570;
            const auto rd = [&](uint32_t a) {
                uint32_t v;
                std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4);
                return v;
            };
            const auto wr = [&](uint32_t a, uint32_t v) { std::memcpy(rdram + (a & 0x01FFFFFFu), &v, 4); };
            const auto inRam = [](uint32_t a) { return a >= 0x00100000u && a < 0x02000000u && !(a & 3); };
            int n = 0;
            for (uint32_t o = rd(kAllObjects); inRam(o) && n < 1024; o = rd(o + kAllNext), ++n)
            {
                if (o == obj || rd(o + kWeaponOwner) != obj)
                    continue;
                wr(o + kHolderPose, rd(o + kOwnPose)); // (as YS::OBJ::detach)
                wr(o + kWeaponOwner, 0u);
                const uint32_t vt = rd(o);
                const uint32_t leave = inRam(vt) ? rd(vt + 0x20) : 0;
                if (inRam(leave))
                    kh2guest::postCall(kh2guest::Call{leave, {o}, {}});
                std::printf("[avatars] %08X, which it held, lets go of it and leaves\n", o);
                std::fflush(stdout);
            }
        }
        // Its motion (+0x140) lets go of nothing: its animation instances
        // (motion +0x108, 8 of them, 8 apart), the motion set's refcount
        // (+0x148) and its callback (+0x194) are the ones our player's
        // motion uses when the avatar wears our look; the motion teardown
        // (FUN_00180CE0) released them and our player's animation was gone
        // (a crash at 0x0017FE84). A few bytes are left behind instead.
        // (Only when it does wear our look: its motion set's data is our
        // player's. A form look of its own (kh2formcache) shares nothing:
        // left behind, its animation instances went on being stepped after
        // its files were let go, from another file's data.)
        uint32_t ourSet = 0;
        if (const uint32_t ours = g_ourPlayerShared.load(std::memory_order_relaxed))
            std::memcpy(&ourSet, rdram + ((ours + 0x140) & 0x01FFFFFFu), 4);
        uint32_t itsSet = 0;
        std::memcpy(&itsSet, rdram + ((obj + 0x140) & 0x01FFFFFFu), 4);
        if (itsSet && itsSet == ourSet)
        {
            std::printf("[avatars] %08X wore our look: its motion's shared parts left alone\n", obj);
            std::fflush(stdout);
            // Only what our player's motion really uses too is left alone:
            // the rest is the avatar's own (an instance left out of the
            // teardown stayed linked in the game's list of them, 0x00347930,
            // after its memory went with the room: the next room change
            // walked that list forever at 0x0011C470).
            const uint32_t motion = (obj + 0x140) & 0x01FFFFFFu;
            const uint32_t oursMotion = (g_ourPlayerShared.load(std::memory_order_relaxed) + 0x140) & 0x01FFFFFFu;
            const uint32_t zero = 0;
            auto shared = [&](uint32_t off, uint32_t count, uint32_t stride) {
                for (uint32_t i = 0; i < count; ++i)
                {
                    uint32_t mine = 0;
                    std::memcpy(&mine, rdram + motion + off + i * stride, 4);
                    if (!mine)
                        continue;
                    for (uint32_t j = 0; j < count; ++j)
                    {
                        uint32_t theirs = 0;
                        std::memcpy(&theirs, rdram + oursMotion + off + j * stride, 4);
                        if (theirs == mine)
                        {
                            std::memcpy(rdram + motion + off + i * stride, &zero, 4);
                            break;
                        }
                    }
                }
            };
            shared(0x108, 8, 8);
            shared(0x148, 1, 4);
            shared(0x194, 1, 4);
            // (and the chain FUN_00180EF0 marks, +0x18C/+0x190: its entries
            // are in the motion file, which a cutscene starting has just
            // filled anew for our player)
            shared(0x18C, 1, 4);
            shared(0x190, 1, 4);
        }
        g_avatarTornAt = nowMs();
        ctx->pc = kObjTeardown; // (a0 and ra as they are: a tail call)
        return;
    }
    kh2::callOriginal(g_teardown, rdram, ctx, runtime);
}


// A party-class object's leave (vtable +0x20, FUN_001D0CE8) clears a player
// pointer (0x00352400) and jumps to the player teardown. The recompiled
// function makes that jump as a plain call of the original, not through the
// table of replaced functions: teardownHook was never reached that way, and
// an avatar made to leave by us was torn down as THE player every time
// (every player pointer cleared, the player's camera and lock-on state
// reset: ours). An avatar's leave goes to teardownHook from here.
constexpr uint32_t kPartyLeave = 0x001D0CE8;
PS2Runtime::RecompiledFunction g_partyLeave = nullptr;
void partyLeaveHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t obj = getRegU32(ctx, 4);
    bool avatar = false;
    if (ctx->pc == kPartyLeave && obj && obj != g_ourPlayerShared.load(std::memory_order_relaxed))
    {
        for (const auto &a : g_avatarObjs)
            avatar = avatar || a.load(std::memory_order_relaxed) == obj;
        for (int i = 0; i < 4; ++i)
            avatar = avatar || (g_leaving[i].load() == obj && nowMs() - g_leavingAt[i].load() < 5000);
        avatar = avatar || kh2puppets::leavingNow() == obj;
    }
    if (!avatar)
    {
        kh2::callOriginal(g_partyLeave, rdram, ctx, runtime);
        return;
    }
    ctx->pc = kPlayerTeardown; // (a0 and ra as they are: the jump the leave makes)
    teardownHook(rdram, ctx, runtime);
}

// Orbs: a prize's effect (FUN_001A52A8, with its type's amounts) gives HP
// through the object's add_hp (0x00187520) from 0x001A5308, to every party
// member: also to the one holding a remote player's place. An orb heals only
// whoever picked it up (their HP comes over as usual), so what an orb gave
// the place here is no heal for them. Potions and Cure come by the sheet's
// own heal (from 0x001A1980) and are.
constexpr uint32_t kAddHp = 0x00187520, kOrbHeal = 0x001A5308;
PS2Runtime::RecompiledFunction g_addHp = nullptr;
std::atomic<uint32_t> g_orbSheet[4] = {};
std::atomic<int32_t> g_orbHp[4] = {};
void addHpHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const int32_t amount = static_cast<int32_t>(getRegU32(ctx, 5));
    // A downed player (downed.h) takes no orbs: the HP orbs of enemies that
    // fell beside them brought them back by themselves, 1 HP at a time.
    if (ctx->pc == kAddHp && amount > 0 && getRegU32(ctx, 31) == kOrbHeal && kh2downed::downNow())
    {
        uint32_t player = 0;
        std::memcpy(&player, rdram + (kh2state::addr::PlayerPtr & 0x01FFFFFFu), 4);
        if (player && getRegU32(ctx, 4) == player)
        {
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
    }
    if (ctx->pc == kAddHp && amount > 0 && getRegU32(ctx, 31) == kOrbHeal)
    {
        uint32_t sheet = 0;
        std::memcpy(&sheet, rdram + ((getRegU32(ctx, 4) + 0x48C) & 0x01FFFFFFu), 4);
        if (sheet)
            for (int i = 0; i < 4; ++i)
            {
                uint32_t cur = g_orbSheet[i].load();
                if (cur == sheet || (cur == 0 && g_orbSheet[i].compare_exchange_strong(cur, sheet)) || cur == sheet)
                {
                    g_orbHp[i].fetch_add(amount);
                    break;
                }
            }
    }
    kh2::callOriginal(g_addHp, rdram, ctx, runtime);
}
// What orbs gave `sheet` since last asked.
int32_t takeOrbHp(uint32_t sheet)
{
    for (int i = 0; i < 4; ++i)
        if (g_orbSheet[i].load() == sheet)
            return g_orbHp[i].exchange(0);
    return 0;
}


// A file's last reference: YS::CACHE_BUFF::Free (0x00170950) drops the count
// (u16 at +2) of the file's cache header (list at *0x0034DCA0: data at +0x30,
// next at +0x3C). An avatar in our player's look uses our player's files
// without a reference of its own (they were there already), and its
// teardown gave one back: the motion file our player still used was freed,
// read over by the next load, and our player's animation was gone (a crash
// at 0x0017FE84 at a mission's end). The last reference to the file our
// player's motion uses is not given back.
constexpr uint32_t kCacheFree = 0x00170950, kCacheHeaders = 0x0034DCA0;
PS2Runtime::RecompiledFunction g_cacheFree = nullptr;
std::atomic<uint32_t> g_remake[4] = {}; // avatars whose Keyblade's files went (cacheFreeHook -> update())
std::atomic<uint32_t> g_ourPlayerForFree{0};
void cacheFreeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    // Within an avatar's teardown (it runs at once after teardownHook, on
    // this thread): the avatar wears a look whose files our player (or the
    // room) had already; it holds no references of its own to give back.
    const int64_t sinceTeardown = nowMs() - g_avatarTornAt.load(std::memory_order_relaxed);
    // (Not a file read for the avatar itself: its form look's own copies,
    // kh2formcache's groups. Those references are its own.)
    bool ownCopy = false;
    if (ctx->pc == kCacheFree && sinceTeardown >= 0 && sinceTeardown < 20)
    {
        const uint32_t a0 = getRegU32(ctx, 4);
        uint32_t hh = 0;
        std::memcpy(&hh, rdram + kCacheHeaders, 4);
        for (int i = 0; i < 2048 && hh >= 0x00100000u && hh < 0x02000000u; ++i)
        {
            uint32_t data = 0, next = 0;
            int32_t g = 0;
            std::memcpy(&data, rdram + hh + 0x30, 4);
            std::memcpy(&next, rdram + hh + 0x3C, 4);
            std::memcpy(&g, rdram + hh + 0x28, 4);
            if (hh == a0 || data == a0)
            {
                ownCopy = kh2formcache::ourGroup(g);
                break;
            }
            hh = next;
        }
    }
    if (ctx->pc == kCacheFree && sinceTeardown >= 0 && sinceTeardown < 20 && !ownCopy)
    {
        static int logged = 0;
        if (logged++ < 20)
        {
            std::printf("[avatars] an avatar's teardown gives back file %08X: kept (not theirs)\n", getRegU32(ctx, 4));
            std::fflush(stdout);
        }
        ctx->pc = getRegU32(ctx, 31);
        return;
    }
    // A file an avatar's Keyblade uses, let go of for the last time: its
    // Keyblade shares our files without a reference of its own, and when our
    // Keyblade changes in the menu the game lets go of ours and reads the new
    // one over them (the avatar's Keyblade then posed from that: null calls
    // at 0x0017FE84 every frame, garbage drawn). That avatar is made again
    // (update()), its Keyblade from its own files.
    if (ctx->pc == kCacheFree)
    {
        const uint32_t a0 = getRegU32(ctx, 4);
        uint32_t hh = 0, header = 0;
        std::memcpy(&hh, rdram + kCacheHeaders, 4);
        for (int i = 0; i < 2048 && hh >= 0x00100000u && hh < 0x02000000u; ++i)
        {
            uint32_t data = 0, next = 0;
            std::memcpy(&data, rdram + hh + 0x30, 4);
            std::memcpy(&next, rdram + hh + 0x3C, 4);
            if (hh == a0 || data == a0)
            {
                header = hh;
                break;
            }
            hh = next;
        }
        uint16_t refs = 0;
        uint32_t data = 0, size = 0;
        if (header)
        {
            std::memcpy(&refs, rdram + header + 2, 2);
            std::memcpy(&data, rdram + header + 0x30, 4);
            std::memcpy(&size, rdram + header + 0x2C, 4);
        }
        constexpr uint32_t kObjState = 0x108, kGoing = 0x10000000u;
        if (header && refs <= 1 && data >= 0x00100000u && size && size < 0x01000000u)
            for (const kh2state::ActorInfo &a : kh2state::actors(rdram))
            {
                if (a.type != 5)
                    continue;
                uint32_t wstate = 0;
                std::memcpy(&wstate, rdram + ((a.address + kObjState) & 0x01FFFFFFu), 4);
                if (wstate & kGoing)
                    continue; // (on its way out already: its own files going with it)
                uint32_t owner = 0;
                std::memcpy(&owner, rdram + ((a.address + kWeaponOwner) & 0x01FFFFFFu), 4);
                bool avatars = false;
                for (const auto &o : g_avatarObjs)
                    avatars = avatars || (owner && o.load(std::memory_order_relaxed) == owner);
                if (!avatars)
                    continue;
                bool uses = false;
                uint32_t usedAt = 0, usedValue = 0;
                for (uint32_t off = 0; off < 0xE00 && !uses; off += 4)
                {
                    uint32_t v = 0;
                    std::memcpy(&v, rdram + ((a.address + off) & 0x01FFFFFFu), 4);
                    // (A pointer: aligned. The Keyblade's +0xDD8 holds flag
                    // bytes, 0x01000101, which is "in" any file that lies
                    // across that address: a townsperson's model going as a
                    // fight began had the avatar made again, whose making
                    // let the model go again, on and on.)
                    uses = (v & 3) == 0 && v >= data && v < data + size;
                    if (uses)
                    {
                        usedAt = off;
                        usedValue = v;
                    }
                }
                if (!uses)
                    continue;
                if (owner == kh2puppets::leavingNow())
                    continue; // (its avatar is being removed right now)
                {
                    uint32_t ostate = 0;
                    std::memcpy(&ostate, rdram + ((owner + kObjState) & 0x01FFFFFFu), 4);
                    if (ostate & kGoing)
                        continue;
                }
                // The Keyblade goes at once (its update reads the file every
                // frame: a bone number from the new file's bytes sent the
                // game into memory that is not there, in a loop without end:
                // the freeze when the host changed Keyblades with a partner
                // who had the same one). Its avatar is made again below.
                wstate |= kGoing;
                std::memcpy(rdram + ((a.address + kObjState) & 0x01FFFFFFu), &wstate, 4);
                for (auto &slot : g_remake)
                {
                    uint32_t expected = 0;
                    if (slot.load() == owner || slot.compare_exchange_strong(expected, owner))
                        break;
                }
                char name[40] = {};
                std::memcpy(name, rdram + header + 4, 36);
                std::printf("[avatars] %s goes, and avatar %08X's Keyblade %08X uses it: the avatar is made again\n",
                            name, owner, a.address);
                std::printf("[avatars]   (entry %04X; its +%03X is %08X, in the file's %08X+%X; from %08X)\n",
                            unsigned(a.entryId), usedAt, usedValue, data, size, getRegU32(ctx, 31));
                std::fflush(stdout);
            }
    }
    // (Diagnostics, KH2_WEAPON_FREE_LOG=1: every weapon file let go of.)
    static const bool weaponFreeLog = std::getenv("KH2_WEAPON_FREE_LOG") != nullptr;
    if (weaponFreeLog && ctx->pc == kCacheFree)
    {
        const uint32_t a0 = getRegU32(ctx, 4);
        uint32_t h = 0;
        std::memcpy(&h, rdram + kCacheHeaders, 4);
        for (int i = 0; i < 2048 && h >= 0x00100000u && h < 0x02000000u; ++i)
        {
            uint32_t data = 0, next = 0;
            std::memcpy(&data, rdram + h + 0x30, 4);
            std::memcpy(&next, rdram + h + 0x3C, 4);
            if (h == a0 || data == a0)
            {
                char name[40] = {};
                uint16_t refs = 0;
                std::memcpy(&refs, rdram + h + 2, 2);
                std::memcpy(name, rdram + h + 4, 39);
                if (std::strstr(name, "W_EX"))
                {
                    std::printf("[avatars] free of %s (header %08X data %08X refs %u) from %08X\n", name, h, data,
                                unsigned(refs), getRegU32(ctx, 31));
                    std::fflush(stdout);
                }
                break;
            }
            h = next;
        }
    }
    // (Diagnostics, KH2_FREE_LOG=1: the frees for a few seconds after an
    // avatar's teardown. Off by default: a room's teardown frees dozens of
    // files, and a line each slowed the room change.)
    static const bool freeLog = [] {
        const char *e = std::getenv("KH2_FREE_LOG");
        return e && *e == '1';
    }();
    if (freeLog && ctx->pc == kCacheFree && sinceTeardown >= 0 && sinceTeardown < 4000)
    {
        const uint32_t a0 = getRegU32(ctx, 4);
        uint32_t h = 0;
        std::memcpy(&h, rdram + kCacheHeaders, 4);
        char name[40] = {};
        uint16_t refs = 0;
        uint32_t found = 0;
        for (int i = 0; i < 400 && h >= 0x00100000u && h < 0x02000000u; ++i)
        {
            uint32_t data = 0, next = 0;
            std::memcpy(&data, rdram + h + 0x30, 4);
            std::memcpy(&next, rdram + h + 0x3C, 4);
            if (h == a0 || data == a0)
            {
                found = h;
                std::memcpy(&refs, rdram + h + 2, 2);
                std::memcpy(name, rdram + h + 4, 39);
                break;
            }
            h = next;
        }
        std::printf("[avatars] free %08X (header %08X %s refs %u) from %08X, %lld ms after a teardown\n", a0, found, name,
                    unsigned(refs), getRegU32(ctx, 31), static_cast<long long>(sinceTeardown));
        std::fflush(stdout);
    }
    kh2::callOriginal(g_cacheFree, rdram, ctx, runtime);
}


// A mission's end: its script calls trap_mission_complete (0x0019FFE8) and
// then plays its ending, which swaps our player's motions. An avatar torn
// down as that ending starts (by the game or by us) took our player's
// animation with it (a crash at 0x0017FE84). Avatars go at the call, in
// play, and stay away until the ending is over.
constexpr uint32_t kMissionComplete = 0x0019FFE8;
PS2Runtime::RecompiledFunction g_missionComplete = nullptr;
std::atomic<int64_t> g_missionEndAt{-100000};
bool g_missionEnding = false; // (update(): from a completion until its ending is over)
void missionCompleteHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kMissionComplete)
    {
        // (Shared missions, mission.h: noted, and left out in tests.)
        const uint32_t v = getRegU32(ctx, 4);
        uint32_t arg = 0;
        if (v >= 0x00100000u && v < 0x02000000u)
            std::memcpy(&arg, rdram + v, 4);
        if (!kh2mission::onComplete(arg, true))
        {
            ctx->pc = getRegU32(ctx, 31);
            return;
        }
        g_missionEndAt = nowMs();
        std::printf("[avatars] the mission is complete: avatars away until its ending is over\n");
        std::fflush(stdout);
    }
    kh2::callOriginal(g_missionComplete, rdram, ctx, runtime);
}


// The party gauge's face: dk::FACE::getFaceSed asks the party member for a
// face image from its own files (FUN_0016C060(obj, ...): obj +0x7A0's file,
// its face entries). Asked of a place holder, the avatar holding that place
// answers instead: the other player's face, not Ping's or Goofy's.
constexpr uint32_t kObjFace = 0x0016C060;
PS2Runtime::RecompiledFunction g_objFace = nullptr;
std::atomic<uint32_t> g_faceProxy[kMaxAvatars] = {}, g_faceAvatar[kMaxAvatars] = {};
void objFaceHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t obj = getRegU32(ctx, 4);
    // Asked of an avatar itself: the HUD's own gauge, while the HUD pointed
    // at a new avatar for a moment (one in a drive form gave us its face).
    // Ours answers.
    bool ownGauge = false;
    if (ctx->pc == kObjFace && obj)
        for (uint32_t i = 0; i < kMaxAvatars; ++i)
            if (g_faceAvatar[i].load(std::memory_order_relaxed) == obj || g_avatarObjs[i].load(std::memory_order_relaxed) == obj)
            {
                if (const uint32_t ours = g_ourPlayerShared.load())
                    SET_GPR_U32(ctx, 4, ours);
                ownGauge = true;
                break;
            }
    // (One still being made is not listed yet: while one is, any
    // player-class object but ours is it.)
    if (ctx->pc == kObjFace && obj && !ownGauge && g_avatarPending.load(std::memory_order_relaxed))
    {
        const uint32_t ours = g_ourPlayerShared.load();
        uint32_t entry = 0;
        std::memcpy(&entry, rdram + ((obj + kh2state::addr::ObjEntry) & 0x01FFFFFFu), 4);
        if (ours && obj != ours && entry >= 0x00100000u && entry < 0x02000000u && rdram[entry + 4] == 0)
        {
            bool proxy = false;
            for (uint32_t i = 0; i < kMaxAvatars; ++i)
                proxy = proxy || g_faceProxy[i].load(std::memory_order_relaxed) == obj;
            if (!proxy)
            {
                SET_GPR_U32(ctx, 4, ours);
                ownGauge = true;
            }
        }
    }
    if (ctx->pc == kObjFace && obj && !ownGauge)
        for (uint32_t i = 0; i < kMaxAvatars; ++i)
            if (g_faceProxy[i].load(std::memory_order_relaxed) == obj)
            {
                const uint32_t avatar = g_faceAvatar[i].load(std::memory_order_relaxed);
                if (avatar)
                    SET_GPR_U32(ctx, 4, avatar);
                break;
            }
    kh2::callOriginal(g_objFace, rdram, ctx, runtime);
}

// The friend gauge reads its face once, when a party member is first set on
// it (FUN_00155300 -> FUN_001542C8, guarded by gauge +0x15A2). An avatar is
// made a few seconds after that, so the gauge is told again once it exists:
// the flag is cleared and the setter called, and the face is asked of the
// place holder (objFaceHook answers with the avatar's).
constexpr uint32_t kFriendGaugeSet = 0x00155300;
PS2Runtime::RecompiledFunction g_friendGaugeSet = nullptr;
constexpr uint32_t kMaxGauges = 8;
std::atomic<uint32_t> g_friendGauges[kMaxGauges] = {};
std::atomic<uint32_t> g_friendGaugeNext{0};
void friendGaugeSetHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t gauge = getRegU32(ctx, 4);
    if (ctx->pc == kFriendGaugeSet && gauge)
    {
        bool known = false;
        for (auto &g : g_friendGauges)
            known = known || g.load() == gauge;
        // (The newest in place of the oldest: the HUD is made anew in some
        // worlds (Halloween Town's, Atlantica's, the Pride Lands' have their
        // own), and with the first four kept for good a new world's gauges
        // were never told of the avatar: they kept the place holder's face.)
        if (!known)
        {
            const uint32_t i = g_friendGaugeNext.fetch_add(1) % kMaxGauges;
            g_friendGauges[i].store(gauge);
            std::printf("[avatars] friend gauge %08X\n", gauge);
            std::fflush(stdout);
        }
    }
    kh2::callOriginal(g_friendGaugeSet, rdram, ctx, runtime);
}
// Re-set every friend gauge showing `proxy`, so its face is read again.
void refreshFace(uint8_t *rdram, uint32_t proxy)
{
    if (!g_friendGaugeSet || !proxy)
        return;
    for (auto &g : g_friendGauges)
    {
        const uint32_t gauge = g.load();
        uint32_t shown = 0;
        if (gauge)
            std::memcpy(&shown, rdram + ((gauge + 0x34) & 0x01FFFFFFu), 4);
        if (!gauge || shown != proxy)
            continue;
        std::printf("[avatars] gauge %08X shows %08X: its face is read again\n", gauge, proxy);
        std::fflush(stdout);
        kh2guest::post([gauge, proxy](const kh2guest::Env &env, uint32_t, bool first) -> std::optional<kh2guest::Call> {
            uint32_t now = 0;
            std::memcpy(&now, env.host(gauge + 0x34), 4);
            if (!first || now != proxy)
                return std::nullopt;
            env.rdram[(gauge + 0x15A2) & 0x01FFFFFFu] = 0;
            return kh2guest::Call{kFriendGaugeSet, {gauge}, {}};
        });
    }
}

std::map<int, std::string> g_names; // character in their party place -> their name

template <typename T> T rd(const uint8_t *ram, uint32_t a)
{
    T v;
    std::memcpy(&v, ram + (a & 0x01FFFFFFu), sizeof(T));
    return v;
}
template <typename T> void wr(uint8_t *ram, uint32_t a, T v) { std::memcpy(ram + (a & 0x01FFFFFFu), &v, sizeof(T)); }
bool inRam(uint32_t a) { return a >= 0x00100000u && a < 0x02000000u; }

// YS::CACHE_BUFF::Clear(group) (0x00170320): when our own drive or revert
// (YS::CHANGEFORM's task, FUN_001B65E0) clears the form groups (no form look
// is read for an avatar for a while after).
constexpr uint32_t kCacheClear = 0x00170320;
PS2Runtime::RecompiledFunction g_cacheClear = nullptr;
std::atomic<int64_t> g_ourDriveClearAt{-100000};
void cacheClearHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t ra = getRegU32(ctx, 31);
    {
        static int logged = 0;
        if (ctx->pc == kCacheClear && logged++ < 20)
        {
            std::printf("[avatars] cache clear %d (from %08X)\n", int32_t(getRegU32(ctx, 4)), ra);
            std::fflush(stdout);
        }
    }
    if (ctx->pc == kCacheClear && ra >= 0x001B65E0u && ra < 0x001B6CA8u)
        g_ourDriveClearAt = nowMs();
    // (A room change's Clear(0): the looks avatars wear stay, kh2formcache.)
    static uint32_t keptRa = 0, keptSp = 0;
    if (ctx->pc == kCacheClear && getRegU32(ctx, 4) == 0)
    {
        kh2formcache::keepThroughClear(rdram, true);
        keptRa = ra;
        keptSp = getRegU32(ctx, 29);
    }
    kh2::callOriginal(g_cacheClear, rdram, ctx, runtime);
    if (keptRa && ctx->pc == keptRa && getRegU32(ctx, 29) == keptSp)
    {
        keptRa = 0;
        kh2formcache::keepThroughClear(rdram, false);
    }
}


double nowSec()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

uint32_t entryRecord(const uint8_t *rdram, uint32_t id)
{
    const uint32_t table = rd<uint32_t>(rdram, kh2state::addr::Obj0Ptr);
    if (!inRam(table))
        return 0;
    const uint32_t count = rd<uint32_t>(rdram, table + 4);
    for (uint32_t i = 0; i < count && i < 4096; ++i)
    {
        const uint32_t rec = table + 8 + i * kEntrySize;
        if ((rd<uint32_t>(rdram, rec) & 0xFFFF) == (id & 0xFFFF))
            return rec;
    }
    return 0;
}

// Some object here wears this entry's look (its files are loaded).
bool lookHere(const uint8_t *rdram, uint16_t entry)
{
    const uint32_t rec = entryRecord(rdram, entry);
    if (!rec)
        return false;
    const char *name = reinterpret_cast<const char *>(rdram + ((rec + kEntryLook) & 0x01FFFFFFu));
    for (const kh2state::ActorInfo &a : kh2state::actors(rdram))
    {
        const uint32_t r = rd<uint32_t>(rdram, a.address + kh2state::addr::ObjEntry);
        if (inRam(r) && std::strncmp(reinterpret_cast<const char *>(rdram + ((r + kEntryLook) & 0x01FFFFFFu)), name, 32) == 0)
            return true;
    }
    return false;
}

// This entry's model file is in the cache (read in, not an old one).
bool lookFilesIn(const uint8_t *rdram, uint16_t entry)
{
    const uint32_t rec = entryRecord(rdram, entry);
    if (!rec)
        return false;
    char look[33] = {};
    std::memcpy(look, rdram + ((rec + kEntryLook) & 0x01FFFFFFu), 32);
    const std::string file = std::string("obj/") + look + ".mdlx";
    uint32_t h = rd<uint32_t>(rdram, kCacheHeaders);
    for (int i = 0; i < 2048 && inRam(h); ++i)
    {
        if (rd<int32_t>(rdram, h + 0x28) < 10000 && rdram[h + 1] == 3 &&
            std::strncmp(reinterpret_cast<const char *>(rdram + h + 4), file.c_str(), 36) == 0)
            return true;
        h = rd<uint32_t>(rdram, h + 0x3C);
    }
    return false;
}

// Hide an object the game's way: its vtable +0x44 (what the event scripts'
// trap_obj_hide calls; YS::OBJ::is_hide then sees 0x80 or 0x100 at +0x10C).
// (A party member's +0x670 is not a ModelObj as a player's is: writing a
// parts mask there wrote into its mesh, and Ping showed as a head.)
std::map<uint32_t, double> g_lastHideAsk; // per object
void show(uint8_t *rdram, uint32_t obj)
{
    const uint32_t vt = inRam(obj) ? rd<uint32_t>(rdram, obj) : 0;
    const uint32_t fn = inRam(vt) ? rd<uint32_t>(rdram, vt + 0x48) : 0;
    if (inRam(fn))
        kh2guest::postCall(kh2guest::Call{fn, {obj}, {}});
}
void hide(uint8_t *rdram, uint32_t obj, double t)
{
    if (rd<uint32_t>(rdram, obj + kObjFlags) & 0x180u)
        return; // hidden
    double &last = g_lastHideAsk[obj];
    if (t - last < 0.5)
        return;
    last = t;
    const uint32_t vt = rd<uint32_t>(rdram, obj);
    const uint32_t fn = inRam(vt) ? rd<uint32_t>(rdram, vt + 0x44) : 0;
    if (!inRam(fn))
        return;
    kh2guest::postCall(kh2guest::Call{fn, {obj}, {}});
}

bool live(const uint8_t *rdram, uint32_t obj)
{
    if (!obj)
        return false;
    for (const kh2state::ActorInfo &a : kh2state::actors(rdram))
        if (a.address == obj)
            return true;
    return false;
}
// Our own drive or revert starting (YS::CHANGEFORM's task, FUN_001B65E0):
// it takes "the player" from the game's player pointers. A new avatar points
// them at itself for its first frames (update() puts them back, a frame
// later): a drive starting then changed the avatar instead of our player
// (our player's motion then called through nothing, the main thread stuck).
// They are ours as it starts.
// A drive or a revert is asked for an object (FUN_001B6B10(player, form));
// the form change then waits for that object to be gone. Asked for an avatar
// (the game's player pointers show one for its first frames), it waited for
// good: the avatar is not what gets changed. It is asked for our player.
constexpr uint32_t kFormStart = 0x001B6B10;
PS2Runtime::RecompiledFunction g_formStart = nullptr;
void formStartHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kFormStart)
    {
        const uint32_t asked = getRegU32(ctx, 4), ours = g_ourPlayerShared.load();
        bool avatar = false;
        for (const auto &av : g_avatarObjs)
            avatar = avatar || (asked && av.load(std::memory_order_relaxed) == asked);
        if (avatar && ours && asked != ours)
        {
            std::printf("[avatars] a form change is asked for the avatar %08X: for our player %08X\n", asked, ours);
            std::fflush(stdout);
            SET_GPR_U32(ctx, 4, ours);
        }
    }
    kh2::callOriginal(g_formStart, rdram, ctx, runtime);
}
constexpr uint32_t kFormTaskBody = 0x001B65E0;
PS2Runtime::RecompiledFunction g_formTaskBody = nullptr;
void formTaskHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kFormTaskBody)
        kh2formcache::hideForDrive(rdram);
    if (ctx->pc == kFormTaskBody)
        if (const uint32_t ours = g_ourPlayerShared.load())
        {
            // (Also an avatar just made, not known to us yet.)
            const uint32_t p = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
            if (p && p != ours && !g_states.empty())
            {
                std::printf("[avatars] our drive starts with the player pointer at %08X: our player %08X\n", p, ours);
                std::fflush(stdout);
                wr<uint32_t>(rdram, kh2state::addr::PlayerPtr, ours);
            }
            for (const auto &av : g_avatarObjs)
                if (const uint32_t obj = av.load(std::memory_order_relaxed))
                    for (uint32_t a : kPlayerRefs)
                        if (rd<uint32_t>(rdram, a) == obj)
                        {
                            std::printf("[avatars] our drive starts with %08X showing avatar %08X: our player %08X\n", a,
                                        obj, ours);
                            std::fflush(stdout);
                            wr<uint32_t>(rdram, a, ours);
                        }
        }
    kh2::callOriginal(g_formTaskBody, rdram, ctx, runtime);
}

// An angle wrapped into (-pi, pi] (FUN_0011C050: adds or takes 2 pi until it
// is): an angle of 1e30 from garbage (a model drawn from data not its own)
// never got there, and the game's main thread spun in it for good. Large or
// not-a-number angles are wrapped at once (0 for not-a-number).
constexpr uint32_t kWrapAngle = 0x0011C050;
PS2Runtime::RecompiledFunction g_wrapAngle = nullptr;
void wrapAngleHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const float x = ctx->f[12];
    if (ctx->pc == kWrapAngle && !(x > -64.0f && x < 64.0f))
    {
        constexpr double kTwoPi = 6.283185307179586;
        double v = std::isfinite(x) ? std::remainder(double(x), kTwoPi) : 0.0;
        ctx->f[0] = float(v);
        static int logged = 0;
        if (logged++ < 10)
        {
            std::printf("[avatars] an angle of %g wrapped at once (from %08X)\n", double(x), getRegU32(ctx, 31));
            std::fflush(stdout);
        }
        ctx->pc = getRegU32(ctx, 31);
        return;
    }
    kh2::callOriginal(g_wrapAngle, rdram, ctx, runtime);
}

// (Diagnostics: a pure virtual call (0x003155C0) ends the game's main
// thread: where it came from, and the code addresses on the stack.)
constexpr uint32_t kPureVirtual = 0x003155C0;
PS2Runtime::RecompiledFunction g_pureVirtual = nullptr;
void pureVirtualHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kPureVirtual)
    {
        const uint32_t sp = getRegU32(ctx, 29);
        std::string trail;
        for (uint32_t o = 0; o < 0x400 && inRam(sp + o); o += 4)
        {
            const uint32_t v = rd<uint32_t>(rdram, sp + o);
            if (v >= 0x00100000u && v < 0x00380000u && (v & 3) == 0)
            {
                char b[16];
                std::snprintf(b, sizeof b, " %08X", v);
                trail += b;
            }
        }
        std::printf("[avatars] pure virtual call from %08X (a0 %08X, s0 %08X, s1 %08X); stack:%s\n", getRegU32(ctx, 31),
                    getRegU32(ctx, 4), getRegU32(ctx, 16), getRegU32(ctx, 17), trail.c_str());
        std::fflush(stdout);
    }
    kh2::callOriginal(g_pureVirtual, rdram, ctx, runtime);
}
// (Diagnostics: a task switch (longjmp, 0x001055B8) into a context with no
// stack or return address: whose, and from where.)
constexpr uint32_t kLongJump = 0x001055B8;
PS2Runtime::RecompiledFunction g_longJump = nullptr;
void longJumpHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kLongJump)
    {
        const uint32_t buf = getRegU32(ctx, 4);
        const uint32_t sp = inRam(buf) ? rd<uint32_t>(rdram, buf + 0x10) : 0, ra = inRam(buf) ? rd<uint32_t>(rdram, buf + 0x30) : 0;
        if (!sp || !ra)
        {
            const uint32_t mySp = getRegU32(ctx, 29);
            std::string trail;
            for (uint32_t o = 0; o < 0x300 && inRam(mySp + o); o += 4)
            {
                const uint32_t v = rd<uint32_t>(rdram, mySp + o);
                if (v >= 0x00100000u && v < 0x00380000u && (v & 3) == 0)
                {
                    char b[24];
                    std::snprintf(b, sizeof b, " +%X:%08X", o, v);
                    trail += b;
                }
            }
            std::printf("[avatars] a task switch into context %08X (sp %08X, ra %08X) from %08X (s0 %08X s1 %08X s2 %08X); stack:%s\n",
                        buf, sp, ra, getRegU32(ctx, 31), getRegU32(ctx, 16), getRegU32(ctx, 17), getRegU32(ctx, 18),
                        trail.c_str());
            std::fflush(stdout);
        }
    }
    kh2::callOriginal(g_longJump, rdram, ctx, runtime);
}
} // namespace

// Making an avatar (a player-class object, in a form or not) writes its kind
// of gauge into "Sora's" sheet for a moment (put back since, puppets.cpp), and
// the HUD (*0x003485EC) picks it up: in a form, our gauge then read "Drive"
// with the Drive bars' colour and number until the form ended. Its label
// (FUN_00157068), the bar's look (the sprite at +0x2F1C, FUN_00155FC0's pick)
// and the number (+0x3CF7: the form bars' digit is set again) worked out once
// more from our sheet, as the HUD does when they change. (The split-screen
// mod's notes on PC: a second Sora's constructor is seen by the HUD.)
void refreshGauge()
{
    auto step = std::make_shared<int>(0);
    kh2guest::post([step](const kh2guest::Env &env, uint32_t last, bool) -> std::optional<kh2guest::Call> {
        const uint32_t hud = rd<uint32_t>(env.rdram, kHud);
        const uint32_t ours = g_ourPlayerShared.load(std::memory_order_relaxed);
        if (hud < 0x00100000u || hud >= 0x02000000u || !ours || rd<uint32_t>(env.rdram, hud + 0x34) != ours)
            return std::nullopt;
        switch ((*step)++)
        {
        case 0:
            return kh2guest::Call{0x00155FC0u, {hud}, {}};
        case 1:
            return kh2guest::Call{0x00138C10u, {hud + 0x2F1C, last}, {}};
        case 2:
            return kh2guest::Call{0x00157068u, {hud}, {}};
        case 3:
            env.rdram[(hud + 0x3CF7) & 0x01FFFFFFu] = 1;
            return std::nullopt;
        default:
            return std::nullopt;
        }
    });
}

bool install(PS2Runtime &runtime)
{
    g_wrapAngle = runtime.lookupFunction(kWrapAngle);
    if (!g_wrapAngle || !runtime.replaceFunction(kWrapAngle, &wrapAngleHook))
        g_wrapAngle = nullptr;
    g_formStart = runtime.lookupFunction(kFormStart);
    if (!g_formStart || !runtime.replaceFunction(kFormStart, &formStartHook))
        g_formStart = nullptr;
    g_formTaskBody = runtime.lookupFunction(kFormTaskBody);
    if (!g_formTaskBody || !runtime.replaceFunction(kFormTaskBody, &formTaskHook))
        g_formTaskBody = nullptr;
    g_longJump = runtime.lookupFunction(kLongJump);
    if (!g_longJump || !runtime.replaceFunction(kLongJump, &longJumpHook))
        g_longJump = nullptr;
    g_pureVirtual = runtime.lookupFunction(kPureVirtual);
    if (!g_pureVirtual || !runtime.replaceFunction(kPureVirtual, &pureVirtualHook))
        g_pureVirtual = nullptr;
    g_control = runtime.lookupFunction(kPlayerControl);
    if (!g_control || !runtime.replaceFunction(kPlayerControl, &controlHook))
    {
        g_control = nullptr;
        return false;
    }
    g_addHp = runtime.lookupFunction(kAddHp);
    if (!g_addHp || !runtime.replaceFunction(kAddHp, &addHpHook))
        g_addHp = nullptr;
    g_cacheFree = runtime.lookupFunction(kCacheFree);
    if (!g_cacheFree || !runtime.replaceFunction(kCacheFree, &cacheFreeHook))
        g_cacheFree = nullptr;
    g_missionComplete = runtime.lookupFunction(kMissionComplete);
    if (!g_missionComplete || !runtime.replaceFunction(kMissionComplete, &missionCompleteHook))
        g_missionComplete = nullptr;
    g_objFace = runtime.lookupFunction(kObjFace);
    if (!g_objFace || !runtime.replaceFunction(kObjFace, &objFaceHook))
        g_objFace = nullptr;
    g_friendGaugeSet = runtime.lookupFunction(kFriendGaugeSet);
    if (!g_friendGaugeSet || !runtime.replaceFunction(kFriendGaugeSet, &friendGaugeSetHook))
        g_friendGaugeSet = nullptr;
    kh2formcache::install(runtime);
    g_cacheClear = runtime.lookupFunction(kCacheClear);
    if (!g_cacheClear || !runtime.replaceFunction(kCacheClear, &cacheClearHook))
        g_cacheClear = nullptr;
    g_partyLeave = runtime.lookupFunction(kPartyLeave);
    if (!g_partyLeave || !runtime.replaceFunction(kPartyLeave, &partyLeaveHook))
    {
        std::fprintf(stderr, "[avatars] could not hook the party leave (0x%08X)\n", kPartyLeave);
        g_partyLeave = nullptr;
    }
    g_teardown = runtime.lookupFunction(kPlayerTeardown);
    if (!g_teardown || !runtime.replaceFunction(kPlayerTeardown, &teardownHook))
        g_teardown = nullptr;
    return true;
}

std::atomic<bool> g_hold{false};
void setHold(bool hold) { g_hold.store(hold); }

bool enabled()
{
    static const bool on = [] {
        // On unless turned off (KH2_AVATARS=0).
        const char *e = std::getenv("KH2_AVATARS");
        return !(e && *e == '0');
    }();
    return on;
}

uint32_t ourPlayer() { return g_ourPlayerShared.load(); }

std::atomic<uint32_t> g_usedSheets[kMaxAvatars] = {};
bool isAvatarSheet(uint32_t sheet)
{
    for (const auto &x : g_usedSheets)
        if (sheet && x.load() == sheet)
            return true;
    return false;
}

std::vector<uint32_t> objects()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<uint32_t> out;
    for (auto &[id, s] : g_states)
    {
        if (s.object)
            out.push_back(s.object);
        if (s.proxy)
            out.push_back(s.proxy);
    }
    return out;
}

uint32_t objectFor(uint8_t playerId)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_states.find(playerId);
    return it == g_states.end() ? 0 : it->second.object;
}

void noteCast(uint32_t avatar)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto &[id, s] : g_states)
        if (s.object == avatar)
            s.castUntil = nowSec() + 2.0;
}

std::vector<kh2partner::Heal> update(uint8_t *rdram, const std::vector<kh2partner::Remote> &remotes)
{
    std::vector<kh2partner::Heal> heals;
    std::map<int, std::string> names;
    const kh2state::State st = kh2state::read(rdram);
    const uint32_t player = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
    const uint16_t room = uint16_t(st.now.world << 8 | st.now.room);
    const bool jumping = rd<uint32_t>(rdram, kh2state::addr::MapJumpTask) != 0;
    const double t = nowSec();
    std::vector<kh2puppets::Override> overrides;
    std::vector<std::pair<uint32_t, int32_t>> guards;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (room != g_room || jumping)
    {
        // A new room: the old one's objects are gone with it.
        g_room = room;
        g_roomSince = t;
        ++g_gen;
        for (auto &[id, s] : g_states)
        {
            s.noPlaceSince = -1;
            s.placeAsked = false;
            s.placeSentOff = 0;
            s.weaponOff = false;
            s.object = 0;
            s.pending = false;
            s.prepared = false;
            s.motion = 0xFFFF;
            s.proxy = 0;
            s.writtenHp = s.writtenMp = -1;
            s.plainLook = false;
            s.hiddenForCut = false;
        }
    }
    // Ours: the object the game made as the player for this room (a new
    // avatar's first updates point PlayerPtr at itself too).
    // (Not a player-class object being made for an avatar: for a moment it
    // is "the player" before its spawn job has told us; not one that has
    // gone, whose address the game's pointers may still hold.)
    bool ourKnown = false;
    for (auto &[id, s] : g_states)
        ourKnown = ourKnown || (s.object && player == s.object) || s.pending;
    ourKnown = ourKnown || justLeft(player);
    if (player && !ourKnown && live(rdram, player) && g_ourPlayer != player)
    {
        std::printf("[avatars] our player is %08X (was %08X)\n", player, g_ourPlayer);
        std::fflush(stdout);
        g_ourPlayer = player;
    }
    g_ourPlayerShared = g_ourPlayer;
    {
        bool pending = false;
        for (auto &[id, s2] : g_states)
            pending = pending || s2.pending;
        g_avatarPending = pending;
    }
    g_ourPlayerForFree = g_states.empty() ? 0u : g_ourPlayer; // (only with avatars about)
    // The game's "a drive form is on" flag (word 0x00351EB8; FUN_001BC568 and
    // the Drive command check it): making a player object in a form sets it,
    // an avatar in the other player's form included, and nothing cleared it
    // when the avatar went back: our own Drive stayed greyed out. It is ours
    // alone: cleared while our player is in no form and none is starting
    // (YS::CHANGEFORM's task, 0x00351184).
    if (!g_states.empty() && g_ourPlayer && live(rdram, g_ourPlayer))
    {
        constexpr uint32_t kDriveOn = 0x00351EB8, kFormTask = 0x00351184;
        uint32_t entry = 0, flag = 0, task = 0;
        std::memcpy(&flag, rdram + kDriveOn, 4);
        std::memcpy(&task, rdram + kFormTask, 4);
        const uint32_t rec = rd<uint32_t>(rdram, g_ourPlayer + kh2state::addr::ObjEntry);
        if (inRam(rec))
            entry = rd<uint32_t>(rdram, rec) & 0xFFFF;
        const bool ourForm = entry && kh2partner::formBaseLook(rdram, uint16_t(entry)) != 0;
        // (Our Drive was greyed while an avatar was being made and for 2.5 s
        // after: a drive started then took the new player-class object's
        // leftovers for our own. The making now puts back the player's own
        // block (0x01C5FFE0-0x01C60040, puppets.cpp), and drives started the
        // frame after each making, or while it was under way, ran clean in
        // about 40 tries, both sides at once. KH2_DRIVE_HOLD_MS=n: the wait
        // back, for tests.)
        bool pendingNow = false;
        for (auto &[id, s2] : g_states)
            pendingNow = pendingNow || s2.pending;
        if (pendingNow)
            g_avatarMadeAt = nowMs();
        static const int64_t holdMs = [] { // (KH2_DRIVE_HOLD_MS: tests)
            const char *e = std::getenv("KH2_DRIVE_HOLD_MS");
            return e ? int64_t(std::atoi(e)) : int64_t(0);
        }();
        const bool hold = !ourForm && !task && nowMs() - g_avatarMadeAt.load() < holdMs;
        if (hold && !(flag & 1))
        {
            flag |= 1u;
            std::memcpy(rdram + kDriveOn, &flag, 4);
            g_heldDrive = true;
        }
        else if (!hold && g_heldDrive)
        {
            g_heldDrive = false;
            if (!ourForm && !task)
            {
                flag &= ~1u;
                std::memcpy(rdram + kDriveOn, &flag, 4);
            }
        }
        if ((flag & 1) && !ourForm && !task && !hold)
        {
            flag &= ~1u;
            std::memcpy(rdram + kDriveOn, &flag, 4);
            static int logged = 0;
            if (logged++ < 10)
            {
                std::printf("[avatars] the drive flag was set for an avatar's form: cleared (our player is in none)\n");
                std::fflush(stdout);
            }
        }
    }
    // Ready to make avatars: our player is here and known (an avatar's first
    // updates point the game's player pointer at itself; ours must be known
    // first), in control, not changing rooms. (It waited 1.5 s more, for no
    // reason found: KH2_AVATAR_SETTLE=seconds puts a wait back, for tests.)
    static const double settleWait = [] {
        const char *e = std::getenv("KH2_AVATAR_SETTLE");
        return e ? std::atof(e) : kh2roomsync::fast() ? 0.0 : 1.5;
    }();
    // (Nor in the moment a room jump is asked for or starting: the game's
    // jump task is set a little after, and an avatar begun in the room being
    // left came out in the next one, taken there for our own player; its
    // removal cleared the game's player pointer, and we followed no more.)
    const bool jumpAsked = kh2roomsync::wallMs() - kh2roomsync::lastJumpMs() < 300;
    const bool settled = st.player.valid && st.control == 0 && !jumping && !jumpAsked && !g_hold.load() && g_ourPlayer == player &&
                         player && t - g_roomSince >= settleWait;
    {
        // (timings: in the room with control, and settled)
        static uint16_t inRoom = 0xFFFF, settledRoom = 0xFFFF;
        if (st.player.valid && st.control == 0 && !jumping && inRoom != room)
        {
            inRoom = room;
            kh2roomsync::timing("control", st.now.world, st.now.room);
        }
        if (jumping)
            inRoom = settledRoom = 0xFFFF;
        if (settled && settledRoom != room)
        {
            settledRoom = room;
            kh2roomsync::timing("settled", st.now.world, st.now.room);
        }
    }
    // Our own drive or revert under way (YS::CHANGEFORM's task, or its clear
    // of the form groups in the last 3 s): no form look is read or made for
    // an avatar meanwhile (our new form's reads first).
    uint32_t driveTask = 0;
    std::memcpy(&driveTask, rdram + 0x00351184u, 4);
    const int64_t driveClearAt = g_ourDriveClearAt.load();
    static int64_t lastTaskMs = -100000; // (and a moment after: the new player's first frames)
    if (driveTask)
        lastTaskMs = nowMs();
    // (It also held for 1.5 s after the task and 3 s after its clear; the
    // task itself is what matters: avatars made the frame it ended, both
    // players driving at once, ran clean. KH2_DRIVE_AFTER_MS=n puts the
    // windows back, for tests.)
    static const int64_t afterTaskMs = [] {
        const char *e = std::getenv("KH2_DRIVE_AFTER_MS");
        return e ? int64_t(std::atoi(e)) : int64_t(0);
    }();
    static const int64_t afterClearMs = afterTaskMs * 2;
    const bool ourDriveBusy = driveTask || nowMs() - lastTaskMs < afterTaskMs || nowMs() - driveClearAt < afterClearMs;
    const bool cutscene = st.control == 3;
    bool ourInForm = false;
    if (g_ourPlayer && live(rdram, g_ourPlayer))
    {
        const uint32_t rec = rd<uint32_t>(rdram, g_ourPlayer + kh2state::addr::ObjEntry);
        ourInForm = inRam(rec) && kh2partner::formBaseLook(rdram, uint16_t(rd<uint32_t>(rdram, rec) & 0xFFFF)) != 0;
    }
    // (Tests, KH2_TEST_DRIVE_AFTER_MS=n: n ms after each avatar is made, our
    // player drives into Valor, and reverts 3 s later: is a drive right after
    // an avatar's making safe?)
    {
        static const int64_t testAfter = [] {
            const char *e = std::getenv("KH2_TEST_DRIVE_AFTER_MS");
            return e ? int64_t(std::atoi(e)) : int64_t(-1);
        }();
        static int64_t lastMade = 0, droveAt = 0;
        const int64_t made = g_avatarMadeAt.load(), nowT = nowMs();
        if (testAfter >= 0 && g_ourPlayer && made != lastMade && nowT - made >= testAfter && !droveAt)
        {
            lastMade = made;
            droveAt = nowT;
            std::printf("[avatars] test: our drive %lld ms after an avatar was made\n", static_cast<long long>(nowT - made));
            std::fflush(stdout);
            kh2guest::postCall(kh2guest::Call{0x001B6B10u, {g_ourPlayer, 1u}, {}});
        }
        else if (droveAt && nowT - droveAt > 3000)
        {
            droveAt = 0;
            const uint32_t pp = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
            if (pp)
                kh2guest::postCall(kh2guest::Call{0x001B6B10u, {pp, 0u}, {}});
            lastMade = g_avatarMadeAt.load();
        }
    }
    // (Diagnostics, KH2_FORM_DIAG=1: our player's motion helper (motion
    // +0xC: the object whose vtable +0x18 FUN_0017FE10 calls) and its
    // animation instances, which file each lies in, and when they change.)
    {
        static const bool diag = [] {
            const char *e = std::getenv("KH2_FORM_DIAG");
            return e && *e == '1';
        }();
        static uint32_t lastPlayer = 0, lastHelper = 0, lastVt = 0, lastSet = 0;
        static int lines = 0;
        if (diag && g_ourPlayer && live(rdram, g_ourPlayer) && lines < 300)
        {
            auto fileOf = [&](uint32_t a) {
                std::string out = "-";
                uint32_t h = rd<uint32_t>(rdram, kCacheHeaders);
                for (int i = 0; i < 2048 && inRam(h); ++i)
                {
                    const uint32_t d = rd<uint32_t>(rdram, h + 0x30), sz = rd<uint32_t>(rdram, h + 0x2C);
                    if (a >= d && a < d + sz)
                    {
                        char n[37] = {};
                        std::memcpy(n, rdram + h + 4, 36);
                        char b[96];
                        std::snprintf(b, sizeof b, "%s(g%d,r%u,s%u)", n, rd<int32_t>(rdram, h + 0x28),
                                      unsigned(rd<uint16_t>(rdram, h + 2)), unsigned(rdram[h + 1]));
                        return std::string(b);
                    }
                    h = rd<uint32_t>(rdram, h + 0x3C);
                }
                return out;
            };
            const uint32_t mo = g_ourPlayer + 0x140;
            const uint32_t set = rd<uint32_t>(rdram, mo), helper = rd<uint32_t>(rdram, mo + 0xC);
            const uint32_t vt = inRam(helper) ? rd<uint32_t>(rdram, helper) : 0;
            if (g_ourPlayer != lastPlayer || helper != lastHelper || vt != lastVt || set != lastSet)
            {
                ++lines;
                std::printf("[formdiag] t=%lld player %08X (form %d) set %08X in %s; helper %08X in %s, vtable %08X "
                            "(+0x18 %08X)\n",
                            static_cast<long long>(kh2roomsync::wallMs()), g_ourPlayer, int(ourInForm), set,
                            fileOf(set).c_str(), helper, fileOf(helper).c_str(), vt,
                            inRam(vt) ? rd<uint32_t>(rdram, vt + 0x18) : 0u);
                for (uint32_t i = 0; i < 8; ++i)
                {
                    const uint32_t inst = rd<uint32_t>(rdram, mo + 0x108 + i * 8);
                    if (inRam(inst))
                        std::printf("[formdiag]   instance %u %08X in %s, vtable %08X\n", i, inst, fileOf(inst).c_str(),
                                    rd<uint32_t>(rdram, inst));
                }
                std::fflush(stdout);
                lastPlayer = g_ourPlayer;
                lastHelper = helper;
                lastVt = vt;
                lastSet = set;
            }
        }
    }
    // (Diagnostics, KH2_FORM_WATCH=1: our form player's motion (+0x140,
    // 0x1A0 bytes), its helper's vtable and its animation instances' handlers,
    // each frame; what changed when they go bad.)
    {
        static const bool watch = [] {
            const char *e = std::getenv("KH2_FORM_WATCH");
            return e && *e == '1';
        }();
        static uint32_t watched = 0;
        static std::vector<uint32_t> last;
        static int reports = 0;
        if (watch && ourInForm && g_ourPlayer && reports < 6)
        {
            auto rd64 = [&](uint32_t x) {
                uint32_t v = 0;
                std::memcpy(&v, rdram + (x & 0x03FFFFFFu), 4);
                return v;
            };
            auto ok = [](uint32_t x) { return x >= 0x00100000u && x < 0x04000000u; };
            const uint32_t mo = g_ourPlayer + 0x140;
            std::vector<uint32_t> now;
            for (uint32_t o = 0; o < 0x1A0; o += 4)
                now.push_back(rd64(mo + o));
            const uint32_t helper = rd64(mo + 0xC);
            now.push_back(ok(helper) ? rd64(helper) : 0); // helper vtable
            for (uint32_t i = 0; i < 8; ++i)
            {
                const uint32_t inst = rd64(mo + 0x108 + i * 8);
                const uint32_t h = ok(inst) ? rd64(inst + 0x14) : 0;
                now.push_back(ok(inst) ? rd64(inst) : 0);
                now.push_back(ok(h) ? rd64(h) : 0); // handler vtable
            }
            if (watched == g_ourPlayer && last.size() == now.size())
            {
                std::string d;
                bool deep = false;
                for (size_t k = 0x68; k < now.size(); ++k)
                    deep = deep || now[k] != last[k];
                for (size_t k = 0; k < now.size() && deep; ++k)
                    if (now[k] != last[k])
                    {
                        char b[48];
                        std::snprintf(b, sizeof b, " %s%zX:%08X->%08X", k < 0x68 ? "+" : "x", k < 0x68 ? k * 4 : k - 0x68,
                                      last[k], now[k]);
                        d += b;
                    }
                bool bad = !ok(now[0x68]) || now[0x68] == 0x00347B88u;
                for (uint32_t i = 0; i < 8; ++i)
                    if (now[0x69 + i * 2] && !now[0x6A + i * 2])
                        bad = true;
                if (!d.empty() && d.size() < 1500)
                {
                    static int lines = 0;
                    if (lines++ < 400)
                        std::printf("[watch] our form player %08X motion changed:%s%s\n", g_ourPlayer, d.c_str(), bad ? "  BAD" : "");
                }
                if (bad)
                    ++reports;
            }
            watched = g_ourPlayer;
            last = now;
        }
    }
    {
        // (Diagnostics: once a room, 3 s in, what the avatars go by.)
        static uint16_t toldRoom = 0xFFFF;
        if (t - g_roomSince > 3.0 && toldRoom != g_room)
        {
            toldRoom = g_room;
            std::printf("[avatars] %02X-%02X: %zu other player(s), settled %d (player %08X ours %08X control %u)%s\n",
                        st.now.world, st.now.room, remotes.size(), int(settled), player, g_ourPlayer, st.control,
                        ourDriveBusy ? ", our drive busy" : "");
            std::fflush(stdout);
        }
    }
    // A mission's ending (from its completion, missionCompleteHook): avatars
    // stay away until it is over: once our player has its control back after
    // the ending's own scene (for a moment, as the ending can run straight
    // into the next scene), or the room is left, or another mission starts.
    // (It was a fixed 30 s: a mission that followed soon after, a wave fight
    // or a boss after its intro, had no avatars for the rest of that time.)
    {
        static int64_t endAt = -100000;
        static bool sawScene = false;
        static double controlSince = -1;
        static uint32_t missionAtEnd = 0;
        const int64_t e = g_missionEndAt.load();
        if (e != endAt)
        {
            endAt = e;
            g_missionEnding = true;
            sawScene = false;
            controlSince = -1;
            missionAtEnd = kh2mission::currentId();
        }
        if (g_missionEnding)
        {
            if (st.control == 3)
                sawScene = true;
            const bool control = st.player.valid && st.control == 0 && !jumping;
            controlSince = control ? (controlSince < 0 ? t : controlSince) : -1.0;
            const char *why = nullptr;
            if (jumping)
                why = "the room is left";
            else if (kh2mission::currentId() != missionAtEnd)
                why = "another mission started";
            else if (sawScene && controlSince >= 0 && t - controlSince > 1.0)
                why = "control is back";
            else if (nowMs() - endAt > 60000)
                why = "a minute passed";
            if (why)
            {
                g_missionEnding = false;
                std::printf("[avatars] the mission's ending is over (%s): avatars back\n", why);
                std::fflush(stdout);
            }
        }
    }
    uint32_t sheetIndex = 0;
    for (const kh2partner::Remote &r : remotes)
    {
        State &s = g_states[r.playerId];
        // Their HP and MP live in the party slot they take (slots 1 and 2:
        // the party gauges, items and Cure all use those), else in a sheet
        // of our own (a third player).
        {
            const uint32_t k = sheetIndex++;
            s.sheet = k < 2 ? kh2state::addr::Slot1 - (k + 1) * kh2state::addr::SlotStride
                            : kSheetBase + (k % kMaxAvatars) * kSheetSize;
        }
        const bool missionEnding = g_missionEnding;
        // A place holder made late here (makePlace) goes with the avatars
        // when the mission ends: the ending's scenes take back the memory its
        // files are in (its motion was read from freed memory: bad accesses
        // and null calls through the ending).
        // The same for a scene in the room; after it the place is made again.
        if ((missionEnding || cutscene) && s.placeAsked && s.proxy && s.proxy != s.placeSentOff && live(rdram, s.proxy))
        {
            std::printf("[avatars] player %u's place %08X, made here, goes for the %s\n", r.playerId + 1, s.proxy,
                        missionEnding ? "mission's ending" : "scene");
            std::fflush(stdout);
            kh2puppets::remove(s.proxy);
            s.placeSentOff = s.proxy;
            s.proxy = 0;
            s.placeAsked = missionEnding;
            s.noPlaceSince = -1;
        }
        const bool here = r.present && r.world == st.now.world && r.room == st.now.room && !missionEnding;
        if (s.object && !live(rdram, s.object))
        {
            s.object = 0;
            s.prepared = false;
        }
        // (Their look not known (a state sent while their room loads has no
        // player): the one they have here stays, and none is made yet. With
        // Sora's own look in its place, a Halloween Town avatar was torn
        // down and made again, and 0054's files, which that world has not,
        // were read: 3.9 MB, ahead of the drive forms' looks wanted then.)
        uint16_t want = r.model ? r.model : s.object ? s.entry : 0x0054;
        static const uint16_t testEntry = [] { // testing: KH2_TEST_AVATAR_ENTRY=0054 (hex)
            const char *e = std::getenv("KH2_TEST_AVATAR_ENTRY");
            return e ? uint16_t(std::strtoul(e, nullptr, 16)) : uint16_t(0);
        }();
        if (testEntry)
            want = testEntry;
        // Their own look, also in a drive form: a form's files read in for an
        // avatar were half there in a crowded room (a mission) when it was
        // made, and its motion crashed; and the form's files our player has
        // (if we are in it too) go when we revert, under the avatar.
        // (KH2_AVATAR_FORMS=0: their base look instead. A form's files are
        // read into the cache for it, see kh2formcache.)
        static const bool forms = [] {
            const char *e = std::getenv("KH2_AVATAR_FORMS");
            return !(e && *e == '0');
        }();
        // (Their form's look again a while after it could not be had: the
        // room for it comes back once an old one is let go.)
        if (s.plainLook && t - s.plainSince > 20.0)
            s.plainLook = false;
        if (const uint16_t base = kh2partner::formBaseLook(rdram, want))
            if (s.plainLook || !forms)
                want = base;
        // Their Keyblade: the entry their own game holds (r.weapon), when it
        // is not the one we hold ourselves (then the game's own is theirs
        // too). A Sora look's Keyblade comes from our save otherwise: every
        // player on a screen held that screen's player's Keyblade.
        uint16_t wantWeapon = 0;
        if (const uint16_t ours = kh2puppets::ownWeaponEntry(); ours && r.weapon && r.weapon != ours && !s.weaponOff)
        {
            const uint32_t wrec = entryRecord(rdram, r.weapon);
            if (wrec && std::memcmp(rdram + wrec + 8, "W_EX010", 7) == 0)
                wantWeapon = r.weapon;
        }
        // A cutscene (its actors are the story's): hidden the game's way
        // until it is over, not torn down (an avatar in our own look shares
        // its motion data with our player: tearing it down at a cutscene's
        // start left our player's motion without its animation, a crash).
        if (cutscene && here && s.object && s.entry == want)
        {
            if (!s.hiddenForCut)
            {
                std::printf("[avatars] player %u's avatar %08X hidden (cutscene)\n", r.playerId + 1, s.object);
                std::fflush(stdout);
                s.hiddenForCut = true;
            }
            hide(rdram, s.object, t);
            continue;
        }
        if (s.hiddenForCut && s.object && !cutscene)
        {
            s.hiddenForCut = false;
            show(rdram, s.object);
        }
        // Not here, or not made yet in a cutscene: away.
        // (A new look waits for our own drive or revert to be done: a
        // player-class object made or torn down while ours is being
        // remade took over our new player's making, which came out with no
        // model: invisible, drawn from null.)
        if (here && !cutscene && s.object && s.entry != want && ourDriveBusy)
            continue;
        // Their base-look avatar is kept for the room: put aside (hidden)
        // while they wear a form, shown again when they revert. Made and torn
        // down with every drive, a base player object shares our own
        // player's motion data: its teardown let go of our animation (a
        // null call in our motion), its making let go of our form's.
        if (s.baseKept && !live(rdram, s.baseKept))
            s.baseKept = 0;
        // (Their look changes while we are in a form too: their form
        // files are read into kh2formcache's batches, out of our form
        // files' way, and their old avatar's teardown leaves alone only what
        // our player's motion really shares.)
        if (here && !cutscene && s.object && s.entry != want)
        {
            const bool oldBase = kh2partner::formBaseLook(rdram, s.entry) == 0;
            const bool newBase = kh2partner::formBaseLook(rdram, want) == 0;
            if (oldBase && !newBase && !s.baseKept)
            {
                std::printf("[avatars] player %u's base avatar %08X kept aside (hidden) while they are in a form\n",
                            r.playerId + 1, s.object);
                std::fflush(stdout);
                hide(rdram, s.object, t);
                s.baseKept = s.object;
                s.baseEntry = s.entry;
                s.object = 0;
                s.prepared = false;
                s.motion = 0xFFFF;
            }
            else if (!oldBase && newBase && s.baseKept && s.baseEntry == want && (!ourInForm || !s.parked))
            {
                if (ourInForm)
                {
                    hide(rdram, s.object, t);
                    s.parked = s.object; // (torn down once we revert)
                }
                else
                    removeAvatar(rdram, s.object);
                std::printf("[avatars] player %u's base avatar %08X back (they reverted)\n", r.playerId + 1, s.baseKept);
                std::fflush(stdout);
                show(rdram, s.baseKept);
                s.object = s.baseKept;
                s.entry = want;
                s.baseKept = 0;
                s.prepared = false;
                s.motion = 0xFFFF;
                s.quietUntil = t + 0.5;
                continue;
            }
        }
        // A base look is made while we are in a form too. (It was not: the
        // null calls in our form player's motion seen then came from the
        // client's reads of the host's enemies in the room's way, which took
        // the place of our form's files, see enemies.cpp; and from a form
        // look's batch taken for Ready after a room change had let its files
        // go, see kh2formcache::want. With both fixed, every form with every
        // other, and room changes in each, ran clean.) KH2_AVATAR_BASE_IN_FORM=0:
        // the old wait until we revert.
        static const bool baseInForm = [] {
            const char *e = std::getenv("KH2_AVATAR_BASE_IN_FORM");
            return !(e && *e == '0');
        }();
        if (here && !cutscene && ourInForm && kh2partner::formBaseLook(rdram, want) == 0 && !s.object && !s.pending &&
            !baseInForm)
        {
            if (settled && t - g_roomSince > 3.0 && s.waitLoggedRoom != g_room)
            {
                s.waitLoggedRoom = g_room;
                std::printf("[avatars] player %u's avatar (entry %04X) waits: we are in a form (made once we revert)\n",
                            r.playerId + 1, want);
                std::fflush(stdout);
            }
            continue;
        }
        // Nor is one torn down while we are in a form: its teardown let go of
        // motion data our form player still used (a pure virtual call in our
        // motion). For a new form look the old avatar is put aside, hidden,
        // and torn down once we have reverted; a base look waits for that.
        if (here && !cutscene && ourInForm && s.object && s.entry != want)
        {
            if (kh2partner::formBaseLook(rdram, want) == 0 || s.parked)
                continue;
            std::printf("[avatars] player %u's avatar %08X put aside (hidden) until we revert: a new look meanwhile\n",
                        r.playerId + 1, s.object);
            std::fflush(stdout);
            hide(rdram, s.object, t);
            s.parked = s.object;
            s.object = 0;
            s.prepared = false;
            s.motion = 0xFFFF;
        }
        if (s.parked && (!live(rdram, s.parked) || (!ourInForm && !ourDriveBusy)))
        {
            if (live(rdram, s.parked))
            {
                std::printf("[avatars] player %u's avatar %08X put aside goes (we reverted)\n", r.playerId + 1, s.parked);
                std::fflush(stdout);
                removeAvatar(rdram, s.parked);
            }
            s.parked = 0;
        }
        // Their place in the party is theirs before their avatar comes:
        // the member there (Donald, Goofy, a world's own) is hidden and
        // still from the moment the room makes it, whether or not they are
        // here yet (it was seen until their avatar took over). Not in a
        // cutscene: its actors are the story's.
        if (!cutscene && kh2roomsync::fast())
        {
            const uint32_t slot = sheetIndex - 1;
            constexpr uint32_t kSummonMode = 0x01D49968;
            const bool summon = rd<uint32_t>(rdram, kSummonMode) != 0;
            const uint32_t proxy = slot < 2 && !summon && !jumping ? rd<uint32_t>(rdram, kFriendTable + slot * 4) : 0;
            if (proxy && live(rdram, proxy) && proxy != g_ourPlayer)
            {
                const uint32_t pf = rd<uint32_t>(rdram, proxy + kObjFlags);
                if (!(pf & kNoAct))
                    wr<uint32_t>(rdram, proxy + kObjFlags, pf | kNoAct);
                hide(rdram, proxy, t);
                if (s.proxy != proxy)
                    kh2roomsync::timing("proxyhidden", st.now.world, st.now.room, int(slot + 1));
                s.proxy = proxy;
            }
        }
        if (!here || cutscene || (s.object && (s.entry != want || s.weapon != wantWeapon)))
        {
            if (!s.object && settled && t - g_roomSince > 3.0 && s.waitLoggedRoom != g_room)
            {
                s.waitLoggedRoom = g_room;
                std::printf("[avatars] player %u's avatar waits: %s (their %02X-%02X%s, ours %02X-%02X)\n", r.playerId + 1,
                            cutscene ? "a cutscene" : "not here", r.world, r.room, r.present ? "" : " not in a room",
                            st.now.world, st.now.room);
                std::fflush(stdout);
            }
            if (s.object)
            {
                std::printf("[avatars] player %u's avatar %08X goes (%s)\n", r.playerId + 1, s.object,
                            !here ? "not here" : cutscene ? "cutscene" : "a new look");
                std::fflush(stdout);
                removeAvatar(rdram, s.object);
                s.object = 0;
                s.prepared = false;
                s.motion = 0xFFFF;
                s.quietUntil = t + 1.0;
            }
            continue;
        }
        if (!s.object)
        {
            // (Why an avatar is not made yet, once a room, after 3 s settled.)
            auto waits = [&](const char *why) {
                if (settled && t - g_roomSince > 3.0 && s.waitLoggedRoom != g_room)
                {
                    s.waitLoggedRoom = g_room;
                    std::printf("[avatars] player %u's avatar (entry %04X) waits: %s\n", r.playerId + 1, want, why);
                    std::fflush(stdout);
                }
            };
            if (s.pending || !settled)
            {
                waits(s.pending ? "its making is under way" : "not settled");
                continue;
            }
            if (!r.model)
            {
                waits("their look is not known yet");
                continue;
            }
            if (ourDriveBusy)
            {
                waits("our drive or revert");
                continue; // (after our drive or revert, see above)
            }
            // Their look's files: a form's (or one not here) read for them
            // into the cache where nothing moves them (kh2formcache); never
            // our own form's, which go when we revert.
            // (With their own Keyblade the look is read for them too: its
            // files where nothing moves them, as a form's.)
            if (kh2partner::formBaseLook(rdram, want) != 0 || wantWeapon ||
                (!lookHere(rdram, want) && !lookFilesIn(rdram, want)))
            {
                const kh2formcache::Look look = kh2formcache::want(rdram, want, wantWeapon);
                if (look == kh2formcache::Look::NoRoom && wantWeapon && kh2partner::formBaseLook(rdram, want) == 0)
                {
                    std::printf("[avatars] no room for player %u's Keyblade (%04X) here: they hold ours\n", r.playerId + 1,
                                wantWeapon);
                    std::fflush(stdout);
                    s.weaponOff = true;
                    continue;
                }
                if (look == kh2formcache::Look::NoRoom && kh2partner::formBaseLook(rdram, want) != 0)
                {
                    std::printf("[avatars] no room for player %u's form look %04X here: their own look\n",
                                r.playerId + 1, want);
                    std::fflush(stdout);
                    s.plainLook = true;
                    s.plainSince = t;
                    continue;
                }
                if (look == kh2formcache::Look::Loading)
                {
                    waits("its look's files are being read");
                    continue;
                }
            }
            s.pending = true;
            s.entry = want;
            s.weapon = wantWeapon;
            s.spawnAskedMs = nowMs();
            const uint32_t gen = g_gen;
            const uint8_t id = r.playerId;
            const uint32_t serial = ++s.askSerial;
            if (wantWeapon)
                std::printf("[avatars] making player %u's avatar (entry %04X, their Keyblade %04X)\n", r.playerId + 1, want,
                            wantWeapon);
            else
                std::printf("[avatars] making player %u's avatar (entry %04X)\n", r.playerId + 1, want);
            std::fflush(stdout);
            kh2puppets::spawnAt(want, r.pos, r.yaw, [id, gen, serial, rdram](uint32_t obj) {
                std::lock_guard<std::mutex> lock(g_mutex);
                State &s = g_states[id];
                // Only the latest asking's answer ends the wait. One asked
                // for just before the room was loaded again (the host's
                // Continue after a party wipe) answered while the next was
                // under way, a third was asked for, and two avatars of the
                // same player stood in the room: one nobody's, and a crash
                // on the way out.
                const bool latest = serial == s.askSerial;
                if (latest)
                    s.pending = false;
                if (!latest || (obj && s.object && s.object != obj && live(rdram, s.object)))
                {
                    if (obj)
                    {
                        std::printf("[avatars] an avatar asked for earlier (%08X) came late: it goes\n", obj);
                        std::fflush(stdout);
                        removeAvatar(rdram, obj);
                    }
                    return;
                }
                if (gen != g_gen || !obj)
                {
                    // (made for a room since left: it goes, the game's
                    // player pointers kept as they were)
                    if (obj)
                    {
                        std::printf("[avatars] an avatar made for the room we left (%08X) goes\n", obj);
                        std::fflush(stdout);
                        removeAvatar(rdram, obj);
                    }
                    return;
                }
                for (auto &t : g_torn) // (a new object at an old one's address)
                    if (t.load() == obj)
                        t.store(0);
                s.object = obj;
                s.prepared = false;
                g_avatarMadeAt = nowMs();
                std::printf("[avatars] player %u's avatar is %08X\n", id + 1, obj);
                kh2roomsync::timing("avatar", uint8_t(g_room >> 8), uint8_t(g_room), id + 1);
                std::fflush(stdout);
                refreshGauge();
            }, -1, {}, wantWeapon);
            continue;
        }
        const uint32_t obj = s.object;
        if (kh2partner::formBaseLook(rdram, s.entry) != 0 || s.weapon)
            kh2formcache::want(rdram, s.entry, s.weapon); // (its files stay while it wears them)
        if (!s.prepared)
        {
            s.prepared = true;
            s.writtenHp = s.writtenMp = -1;
            s.quietUntil = t + 1.0;
            s.madeAt = t;
            const uint32_t from = rd<uint32_t>(rdram, obj + kObjSheet);
            if (inRam(from) && s.sheet >= kSheetBase) // (a party slot's is the game's own)
                std::memcpy(rdram + s.sheet, rdram + from, kSheetSize);
            wr<uint32_t>(rdram, obj + kObjSheet, s.sheet);
        }
        const uint32_t flags = rd<uint32_t>(rdram, obj + kObjFlags);
        if (!(flags & kNoAct))
            wr<uint32_t>(rdram, obj + kObjFlags, flags | kNoAct);
        // A form's look whose files never came (a room with no room for
        // them): the avatar has no model (+0x7AC) and is not drawn. Their own
        // look instead, for this room.
        if (!s.plainLook && t - s.madeAt > 4.0 && rd<uint32_t>(rdram, obj + kObjModelData) == 0 &&
            kh2partner::formBaseLook(rdram, s.entry))
        {
            std::printf("[avatars] player %u's avatar (look %04X) has no model here: their own look instead\n",
                        r.playerId + 1, s.entry);
            std::fflush(stdout);
            s.plainLook = true;
            s.plainSince = t;
        }
        // Their name for the character in their party place (the party
        // gauge, item targets, menus: names.h).
        if (!r.name.empty() && st.now.world < 0x20 && sheetIndex <= 2)
        {
            const uint8_t raw = rd<uint8_t>(rdram, kh2state::addr::Save + 0x3534 + uint32_t(st.now.world) * 4u + sheetIndex);
            const uint8_t character = raw & 0x7F;
            if (character > 0 && character < 16 && !(raw & 0x80))
                names[character] = r.name;
            // A world's own companion there (bit 7: Ping is 0x83, not her
            // character number; or Mulan, 3, who is Ping in her disguise):
            // the world companions' names (characters 3-15, Ping is 14) are
            // theirs; only one of them is in a party.
            if ((raw & 0x80) || (character >= 3 && character < 16))
                for (int c = 3; c <= 15; ++c)
                    names[c] = r.name;
        }
        // Their place in the party: the member in slot (index + 1), hidden
        // and frozen where the avatar is, on the avatar's sheet. The party
        // gauge shows it, items and Cure can be used on it, and what they
        // give goes to its player as a heal.
        {
            const uint32_t slot = sheetIndex - 1; // 0 or 1 (party slots 1 and 2)
            // Not while a summon is on (YS::SUMMON::GetMode, 0x01D49968): the
            // summon sends the party away first (YS::SACRIFICE, which waits
            // until each member has gone) and then takes a party place
            // itself. A place kept frozen and hidden never went, and the
            // summon in the place after it was taken for theirs: hidden,
            // frozen, with their face on the gauge (the world stayed dark
            // behind a summon that never came).
            constexpr uint32_t kSummonMode = 0x01D49968;
            const bool summon = rd<uint32_t>(rdram, kSummonMode) != 0;
            const uint32_t proxy = slot < 2 && !summon ? rd<uint32_t>(rdram, kFriendTable + slot * 4) : 0;
            const uint32_t was = s.proxy;
            s.proxy = proxy && live(rdram, proxy) && proxy != obj ? proxy : 0;
            // A room made for the player alone (a mission with a guest
            // fighter, a solo boss) has no party member to hold their place:
            // no gauge for them, and nothing to use a potion on (a downed
            // player there could not be brought back). Made once the room
            // has settled.
            if (s.proxy || summon || !settled || g_missionEnding || slot >= 2)
                s.noPlaceSince = -1;
            else if (s.noPlaceSince < 0)
                s.noPlaceSince = t;
            else if (t - s.noPlaceSince > 2.0 && !s.placeAsked)
            {
                s.placeAsked = true;
                kh2partner::makePlace(rdram, int(slot) + 1, r.pos, r.yaw);
            }
            if (was && was != s.proxy && live(rdram, was))
            {
                // No longer anyone's place: seen again, and acting.
                const uint32_t wf = rd<uint32_t>(rdram, was + kObjFlags);
                if (wf & kNoAct)
                    wr<uint32_t>(rdram, was + kObjFlags, wf & ~kNoAct);
                show(rdram, was);
            }
            if (s.proxy)
            {
                // On their sheet (a place holder made late, kh2partner::
                // makePlace, takes a sheet of its own: a potion used on it
                // healed nobody).
                if (rd<uint32_t>(rdram, s.proxy + kObjSheet) != s.sheet)
                {
                    std::printf("[avatars] player %u's place %08X was on sheet %08X: on theirs (%08X) now\n", r.playerId + 1,
                                s.proxy, rd<uint32_t>(rdram, s.proxy + kObjSheet), s.sheet);
                    std::fflush(stdout);
                    wr<uint32_t>(rdram, s.proxy + kObjSheet, s.sheet);
                    s.quietUntil = t + 0.5;
                }
                const uint32_t pf = rd<uint32_t>(rdram, s.proxy + kObjFlags);
                if (!(pf & kNoAct))
                    wr<uint32_t>(rdram, s.proxy + kObjFlags, pf | kNoAct);
                hide(rdram, s.proxy, t);
                if (std::getenv("KH2_AVATAR_LOG"))
                {
                    static int n = 0;
                    if (++n % 120 == 1)
                    {
                        float pp[3];
                        std::memcpy(pp, rdram + s.proxy + 0x540, 12);
                        std::printf("[avatars] proxy %08X (flags %08X model %08X parts %08X) at %.0f,%.0f,%.0f; near it:\n", s.proxy,
                                    rd<uint32_t>(rdram, s.proxy + kObjFlags),
                                    rd<uint32_t>(rdram, s.proxy + kObjModel),
                                    inRam(rd<uint32_t>(rdram, s.proxy + kObjModel))
                                        ? rd<uint32_t>(rdram, rd<uint32_t>(rdram, s.proxy + kObjModel) + kModelParts)
                                        : 0u,
                                    pp[0], pp[1], pp[2]);
                        for (const kh2state::ActorInfo &a : kh2state::actors(rdram))
                        {
                            const float dx = a.pos[0] - pp[0], dz = a.pos[2] - pp[2];
                            if (dx * dx + dz * dz < 200.0f * 200.0f)
                                std::printf("[avatars]   %08X type %u %.32s (owner+570 %08X)\n", a.address,
                                            unsigned(a.type), a.name, rd<uint32_t>(rdram, a.address + kWeaponOwner));
                        }
                        std::fflush(stdout);
                    }
                }
                kh2puppets::Override po;
                po.object = s.proxy;
                std::memcpy(po.pos, r.pos, sizeof(po.pos));
                po.yaw = r.yaw;
                overrides.push_back(po);
            }
        }
        if (std::getenv("KH2_AVATAR_LOG"))
        {
            static int n = 0;
            if (++n % 60 == 0)
                std::printf("[avatars] player %u: sheet %08X hp %d/%d mp %d (written %d) proxy %08X\n", r.playerId + 1,
                            s.sheet, rd<int32_t>(rdram, s.sheet), rd<int32_t>(rdram, s.sheet + 4),
                            rd<int32_t>(rdram, s.sheet + 0x180), s.writtenHp, s.proxy);
        }
        if (r.maxHp > 0)
        {
            // What this game added since we wrote it (a potion, Cure) is a
            // heal for them.
            const int32_t hpNow = rd<int32_t>(rdram, s.sheet + kh2state::addr::SlotHp);
            const int32_t mpNow = rd<int32_t>(rdram, s.sheet + kh2state::addr::SlotMp);
            kh2partner::Heal h;
            h.playerId = r.playerId;
            const bool quiet = t < s.quietUntil;
            const int32_t orb = takeOrbHp(s.sheet); // (an orb picked up here: not theirs)
            if (s.writtenHp >= 0 && hpNow > s.writtenHp + orb && !quiet)
                h.hp = hpNow - s.writtenHp - orb;
            else if (orb > 0 && s.writtenHp >= 0 && hpNow > s.writtenHp)
            {
                std::printf("[avatars] an orb gave player %u's place %d HP here: theirs is their own\n",
                            r.playerId + 1, hpNow - s.writtenHp);
                std::fflush(stdout);
            }
            // (MP: the game recharges a party slot's MP by itself, in small
            // steps; only an Ether-sized rise is ours.)
            if (s.writtenMp >= 0 && mpNow >= s.writtenMp + 10 && !quiet)
                h.mp = mpNow - s.writtenMp;
            if (h.hp > 0 || h.mp > 0)
            {
                std::printf("[avatars] player %u healed here: +%d HP, +%d MP\n", r.playerId + 1, h.hp, h.mp);
                std::fflush(stdout);
                heals.push_back(h);
            }
            const int32_t hp = std::max<int32_t>(1, std::min(r.hp + h.hp, r.maxHp));
            const int32_t mp = std::max<int32_t>(0, std::min(r.mp + h.mp, r.maxMp));
            wr<int32_t>(rdram, s.sheet + kh2state::addr::SlotMaxHp, r.maxHp);
            wr<int32_t>(rdram, s.sheet + kh2state::addr::SlotHp, hp);
            wr<int32_t>(rdram, s.sheet + kh2state::addr::SlotMaxMp, r.maxMp);
            wr<int32_t>(rdram, s.sheet + kh2state::addr::SlotMp, mp);
            s.writtenHp = hp;
            s.writtenMp = mp;
        }
        kh2puppets::Override o;
        o.object = obj;
        std::memcpy(o.pos, r.pos, sizeof(o.pos));
        o.yaw = r.yaw;
        overrides.push_back(o);
        const uint32_t motion = r.motion == 0xFFFFu ? 0u : r.motion;
        if (t < s.castUntil)
        {
            guards.emplace_back(obj, -1); // its own (the cast's)
            s.motion = 0xFFFF;
            continue;
        }
        guards.emplace_back(obj, static_cast<int32_t>(motion));
        const uint32_t playing = rd<uint32_t>(rdram, obj + kh2state::addr::ObjMotionIndex);
        ++s.sinceMotion;
        if (motion != s.motion || (playing != motion && s.sinceMotion > 4))
        {
            s.motion = motion;
            s.sinceMotion = 0;
            kh2puppets::postMotion(obj, motion, 4.0f);
        }
    }
    // Players who left the session.
    for (auto it = g_states.begin(); it != g_states.end();)
    {
        bool still = false;
        for (const kh2partner::Remote &r : remotes)
            still = still || r.playerId == it->first;
        if (!still)
        {
            if (it->second.object)
                removeAvatar(rdram, it->second.object);
            if (it->second.parked && live(rdram, it->second.parked))
                removeAvatar(rdram, it->second.parked);
            if (it->second.baseKept && live(rdram, it->second.baseKept))
                removeAvatar(rdram, it->second.baseKept);
            if (it->second.proxy && live(rdram, it->second.proxy))
                show(rdram, it->second.proxy);
            it = g_states.erase(it);
        }
        else
            ++it;
    }
    // The game's "player" pointers stay on ours.
    if (g_ourPlayer)
        for (auto &[id, s] : g_states)
            if (s.object)
                for (uint32_t a : kPlayerRefs)
                    if (rd<uint32_t>(rdram, a) == s.object)
                    {
                        static int logged = 0;
                        if (logged++ < 40)
                        {
                            std::printf("[avatars] player pointer %08X showed avatar %08X: back to our player %08X%s\n", a,
                                        s.object, g_ourPlayer, live(rdram, g_ourPlayer) ? "" : " (not live!)");
                            std::fflush(stdout);
                        }
                        wr<uint32_t>(rdram, a, g_ourPlayer);
                    }
    // The command/drive HUD (*0x003485EC) keeps the player it shows at +0x34,
    // picked up again while an avatar is being made: without this the drive
    // gauge loses its label and follows the avatar.
    if (g_ourPlayer)
    {
        const uint32_t hud = rd<uint32_t>(rdram, kHud);
        // (Always ours: an avatar gone since, or one being made, left there
        // too; the client's drive gauge read an avatar's sheet, 0.)
        if (hud >= 0x00100000u && hud < 0x02000000u && live(rdram, g_ourPlayer) && !g_states.empty() && rd<uint32_t>(rdram, hud + 0x34) != 0 &&
            rd<uint32_t>(rdram, hud + 0x34) != g_ourPlayer)
        {
            static int logged = 0;
            if (logged++ < 10)
            {
                std::printf("[avatars] the HUD showed %08X: back to our player %08X\n",
                            rd<uint32_t>(rdram, hud + 0x34), g_ourPlayer);
                std::fflush(stdout);
            }
            wr<uint32_t>(rdram, hud + 0x34, g_ourPlayer);
        }
    }
    {
        uint32_t j = 0;
        for (auto &[id, st2] : g_states)
            if (j < kMaxAvatars)
            {
                const uint32_t faceProxy = st2.object && st2.prepared ? st2.proxy : 0u;
                const uint32_t faceAvatar = st2.object && st2.prepared ? st2.object : 0u;
                const uint32_t wasProxy = g_faceProxy[j].exchange(faceProxy);
                const uint32_t wasAvatar = g_faceAvatar[j].exchange(faceAvatar);
                if (faceAvatar && (faceAvatar != wasAvatar || faceProxy != wasProxy))
                    refreshFace(rdram, faceProxy);
                g_usedSheets[j++].store(st2.object || st2.proxy ? st2.sheet : 0u);
            }
        for (; j < kMaxAvatars; ++j)
        {
            g_usedSheets[j].store(0);
            g_faceProxy[j].store(0);
            g_faceAvatar[j].store(0);
        }
    }
    {
        uint32_t i = 0;
        for (auto &[id, st2] : g_states)
            if (st2.object && i < kAvatarObjSlots)
                g_avatarObjs[i++].store(st2.object);
        for (auto &[id, st2] : g_states) // (and those put aside)
            for (uint32_t o : {st2.parked, st2.baseKept})
                if (o && i < kAvatarObjSlots)
                    g_avatarObjs[i++].store(o);
        for (; i < kAvatarObjSlots; ++i)
            g_avatarObjs[i].store(0);
    }
    kh2puppets::setOverrides(overrides, 2);
    kh2puppets::setMotionGuards(guards, 1);
    // Avatars whose Keyblade's files went (cacheFreeHook): made again.
    for (auto &slot : g_remake)
    {
        const uint32_t obj = slot.exchange(0);
        if (!obj)
            continue;
        for (auto &[id, st2] : g_states)
            for (uint32_t *o : {&st2.object, &st2.parked, &st2.baseKept})
                if (*o == obj)
                {
                    std::printf("[avatars] player %u's avatar %08X is made again (its Keyblade's files went)\n", id + 1,
                                obj);
                    std::fflush(stdout);
                    if (live(rdram, obj))
                        removeAvatar(rdram, obj);
                    *o = 0;
                    if (o == &st2.object)
                    {
                        st2.prepared = false;
                        st2.motion = 0xFFFF;
                    }
                }
    }
    g_names = names;
    return heals;
}

namespace
{
void removeAvatar(uint8_t *rdram, uint32_t obj)
{
    {
        const uint32_t i = g_leavingNext.fetch_add(1) % 4;
        g_leavingAt[i].store(nowMs());
        g_leaving[i].store(obj);
    }
    std::vector<uint32_t> keep(std::begin(kPlayerRefs), std::end(kPlayerRefs));
    const uint32_t hud = rd<uint32_t>(rdram, kHud);
    if (inRam(hud))
        keep.push_back(hud + 0x34);
    kh2puppets::removeKeeping(obj, std::move(keep), [](uint32_t o) {
        const int64_t t = nowMs();
        for (int i = 0; i < 8; ++i)
            if (g_torn[i].load() == o && t - g_tornAt[i].load() < 2000)
                return true;
        return false;
    });
}
} // namespace

std::map<int, std::string> names()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_names;
}

void reset(uint8_t *rdram)
{
    (void)rdram;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto &[id, s] : g_states)
    {
        if (s.object)
            removeAvatar(rdram, s.object);
        if (s.parked && live(rdram, s.parked))
            removeAvatar(rdram, s.parked);
        if (s.baseKept && live(rdram, s.baseKept))
            removeAvatar(rdram, s.baseKept);
        if (s.proxy && live(rdram, s.proxy))
            show(rdram, s.proxy); // the party member is theirs again
    }
    g_states.clear();
    kh2formcache::reset(rdram);
    for (auto &a : g_avatarObjs)
        a.store(0);
    kh2puppets::setOverrides({}, 2);
    kh2puppets::setMotionGuards({}, 1);
}
} // namespace kh2avatars
