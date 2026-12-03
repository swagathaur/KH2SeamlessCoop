#include "downed.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "game_state.h"
#include "guest_call.h"
#include "hle_call.h"
#include "host_input.h"
#include "pgs_renderer.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

namespace kh2downed
{
namespace
{
constexpr uint32_t kDied = 0x001D0D60;     // the player has died: Tinker Bell, Mickey, or the fall and the Game Over
constexpr uint32_t kFall = 0x0017F488;     // the motion start YS::SORA::_OVR__dead uses (MOTION*, id, f12, f13)
constexpr uint32_t kFallMotion = 0x36;
// YS::OBJ::change_action(ACTION::ID): the player's "dead" action holds the
// fall's pose (what YS::SORA::_OVR__dead changes to), 0 is the everyday one.
constexpr uint32_t kChangeAction = 0x0016BD60;
constexpr uint32_t kActionDead = 0x29, kActionIdle = 0;

PS2Runtime::RecompiledFunction g_died = nullptr;
// What the game thread may do when the player dies (set by tick()).
std::atomic<bool> g_mayGoDown{false}; // someone else in the session still stands
std::atomic<bool> g_lastStanding{false}; // in a session, and everyone else is down
// What the game thread did.
std::atomic<bool> g_wentDown{false}; // died, and was kept from the Game Over
std::atomic<bool> g_diedLast{false}; // died as the last one standing: the game's own Game Over
std::atomic<bool> g_letDie{false};   // everyone is down: the death we kept back is the game's now

bool g_downed = false;
double g_downedAt = 0;
bool g_wiped = false; // everyone down: the Game Over is under way
double g_wipedAt = 0;

double g_lastFall = -100;
double g_eventSince = -1; // down, and the game's control has been elsewhere since then
bool g_noFall = false; // the fall left the bind pose for this player's character (reset with the session)
std::vector<bool> g_othersDown;

double now()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

template <typename T> T rd(const uint8_t *ram, uint32_t a)
{
    T v;
    std::memcpy(&v, ram + (a & 0x01FFFFFFu), sizeof(T));
    return v;
}
template <typename T> void wr(uint8_t *ram, uint32_t a, T v) { std::memcpy(ram + (a & 0x01FFFFFFu), &v, sizeof(T)); }

constexpr uint32_t slot() { return kh2state::addr::Slot1; }

// FUN_001D0D60(player): the player's HP has run out. EE thread.
void diedHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    if (ctx->pc == kDied)
    {
        const uint32_t obj = getRegU32(ctx, 4);
        static const bool log = std::getenv("KH2_DOWN_LOG") != nullptr;
        if (log)
        {
            std::printf("[downed] died: %08X (player %08X) from %08X; may go down %d, last standing %d, down %d\n", obj,
                        rd<uint32_t>(rdram, kh2state::addr::PlayerPtr), getRegU32(ctx, 31), int(g_mayGoDown.load()),
                        int(g_lastStanding.load()), int(g_wentDown.load()));
            std::fflush(stdout);
        }
        if (obj && obj == rd<uint32_t>(rdram, kh2state::addr::PlayerPtr))
        {
            if (g_letDie.load())
                ; // (everyone is down: the game's own death, whatever it is here: a mission's failure, the Game Over)
            else if (g_wentDown.load() || g_mayGoDown.load())
            {
                // Down, not dead: no fall of the game's (its "dead" action
                // has no way back), no Game Over. tick() does the rest.
                g_wentDown = true;
                ctx->pc = getRegU32(ctx, 31);
                return;
            }
            else if (g_lastStanding.load())
                g_diedLast = true;
        }
    }
    kh2::callOriginal(g_died, rdram, ctx, runtime);
}

void standUp(const char *why)
{
    // Out of the "dead" action (if the player is still the one who fell).
    // (and out of the fall: the everyday action does not start its motion
    // over a motion that has ended.)
    kh2guest::post([step = 0](const kh2guest::Env &env, uint32_t, bool) mutable -> std::optional<kh2guest::Call> {
        const uint32_t player = rd<uint32_t>(env.rdram, kh2state::addr::PlayerPtr);
        if (!player || player >= 0x02000000u)
            return std::nullopt;
        switch (step++)
        {
        case 0:
            return kh2guest::Call{kChangeAction, {player, kActionIdle}, {}};
        case 1:
            return kh2guest::Call{kFall, {player + kh2state::addr::ObjMotion, 0u}, {0.0f, 0.0f}};
        default:
            return std::nullopt;
        }
    });
    g_downed = false;
    g_wentDown = false;
    kh2input::setGameBlocked(false);
    std::printf("[downed] back on your feet (%s)\n", why);
    std::fflush(stdout);
    kh2pgs::toast(std::string("Back on your feet (") + why + ")");
}

// The player falls (and stays down: started again if their own action code
// has moved them on).
void fall(uint8_t *rdram)
{
    const uint32_t player = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
    if (!player || player >= 0x02000000u)
        return;
    g_lastFall = now();
    if (g_noFall)
        return;
    // Only if the character has the motion: Roxas's sets have no 0x36, and
    // starting it left him in his bind pose (arms out) until the next room.
    constexpr uint32_t kMotionIsExist = 0x001805A8; // YS::MOTION::is_exist(int)
    const uint32_t motion = player + kh2state::addr::ObjMotion;
    kh2guest::post([motion, player, step = 0](const kh2guest::Env &, uint32_t result, bool) mutable -> std::optional<kh2guest::Call> {
        switch (step++)
        {
        case 0:
            return kh2guest::Call{kMotionIsExist, {motion, kFallMotion}, {}};
        case 1:
        {
            if (result)
                return kh2guest::Call{kFall, {motion, kFallMotion}, {0.0f, 0.0f}};
            step = 3;
            static bool told = false;
            if (!told)
            {
                told = true;
                std::printf("[downed] this character has no fall motion; staying up while down\n");
                std::fflush(stdout);
            }
            return std::nullopt;
        }
        case 2:
            return kh2guest::Call{kChangeAction, {player, kActionDead}, {}};
        default:
            return std::nullopt;
        }
    });
}

// The death we kept back, now: the game's own (the Game Over; in a mission,
// its failure), as when alone.
void gameOver()
{
    g_letDie = true;
    kh2guest::post([](const kh2guest::Env &env, uint32_t, bool first) -> std::optional<kh2guest::Call> {
        // (g_letDie stays until the party is back: in a Drive form the death
        // first reverts the form, and the player who then dies is a new one.)
        if (!first)
            return std::nullopt;
        const uint32_t player = rd<uint32_t>(env.rdram, kh2state::addr::PlayerPtr);
        if (!player || player >= 0x02000000u)
            return std::nullopt;
        return kh2guest::Call{kDied, {player}, {}};
    });
}
} // namespace

bool install(PS2Runtime &runtime)
{
    g_died = runtime.lookupFunction(kDied);
    if (!g_died || !runtime.replaceFunction(kDied, &diedHook))
    {
        std::fprintf(stderr, "[downed] could not hook the player's death (0x%08X): no downed players\n", kDied);
        g_died = nullptr;
        return false;
    }
    return true;
}

bool downed() { return g_downed || g_wiped; }
bool wiped() { return g_wiped; }
bool downNow() { return g_wentDown.load(); }

void reset(uint8_t *rdram)
{
    g_mayGoDown = false;
    g_lastStanding = false;
    if (g_downed)
    {
        // The session is over with us down: nobody is left to heal us, and
        // a Game Over now would run into the way back to our own story
        // (leaving reloads the room: the two together left a black screen).
        // Up with 1 HP.
        if (rd<int32_t>(rdram, slot()) <= 0)
            wr<int32_t>(rdram, slot(), 1);
        standUp("the session ended");
    }
    if (g_wiped)
    {
        kh2input::setGameBlocked(false);
        kh2input::setForcedButtons(0);
    }
    g_wiped = false;
    g_diedLast = false;
    g_letDie = false;
    g_noFall = false;
    g_othersDown.clear();
}

bool revive(uint8_t *rdram, int32_t hp)
{
    if (!g_downed || g_wiped || hp <= 0)
        return false;
    const int32_t maxHp = rd<int32_t>(rdram, slot() + 4);
    wr<int32_t>(rdram, slot(), hp < maxHp ? hp : maxHp);
    standUp("a partner healed you");
    return true;
}

void tick(uint8_t *rdram, bool session, const std::vector<Other> &others)
{
    const kh2state::State st = kh2state::read(rdram);
    const bool inWorld = st.player.valid && st.now.world != 0 && st.now.world != 0xFF;
    int present = 0, standing = 0;
    for (const Other &o : others)
    {
        present += o.present ? 1 : 0;
        standing += o.present && !o.downed ? 1 : 0;
    }

    // The others going down and getting up.
    if (g_othersDown.size() != others.size())
        g_othersDown.assign(others.size(), false);
    for (size_t i = 0; i < others.size(); ++i)
        if (others[i].downed != g_othersDown[i])
        {
            g_othersDown[i] = others[i].downed;
            const std::string text = others[i].downed ? others[i].name + " is down! Heal them (Cure, a potion) to bring them back"
                                                      : others[i].name + " is back on their feet";
            std::printf("[downed] %s\n", text.c_str());
            std::fflush(stdout);
            kh2pgs::toast(text, 5.0);
        }

    if (!session)
    {
        reset(rdram);
        return;
    }
    // (For the game thread: what a death means right now.)
    // A client's game never runs a Game Over of its own in a session: the
    // party's is the host's (its Continue or load brings everyone back), so
    // a client only ever goes down. (Its own Game Over was skipped as a
    // scene with the host's, and closed as a menu when the host moved on:
    // the client was left dead in the room with nothing to confirm.)
    bool client = false, hostBack = false;
    for (const Other &o : others)
        if (o.host)
        {
            client = true;
            hostBack = o.present && !o.downed;
        }
    g_mayGoDown = client ? present > 0 : !g_wiped && standing > 0;
    g_lastStanding = !client && !g_wiped && present > 0 && standing == 0;

    const int32_t hp = rd<int32_t>(rdram, slot());
    const auto fullHp = [&] {
        wr<int32_t>(rdram, slot(), rd<int32_t>(rdram, slot() + kh2state::addr::SlotMaxHp));
        wr<int32_t>(rdram, slot() + kh2state::addr::SlotMp, rd<int32_t>(rdram, slot() + kh2state::addr::SlotMaxMp));
    };
    if (client)
    {
        kh2input::setForcedButtons(0);
        if (!g_downed)
            g_wiped = false;
        else if (!g_wiped && present > 0 && standing == 0)
        {
            g_wiped = true;
            g_wipedAt = now();
            std::printf("[downed] everyone is down: the host's Game Over (we wait, and follow its Continue)\n");
            std::fflush(stdout);
            kh2pgs::toast("Everyone is down: waiting for the host", 6.0);
        }
        else if (g_wiped && hostBack && inWorld && st.control == 0 && now() - g_wipedAt > 1.0)
        {
            // The host is back in the world: so are we, as after a Continue.
            g_wiped = false;
            fullHp();
            standUp("the host continued");
            return;
        }
    }
    else if (g_wiped)
    {
        const double t = now();
        kh2input::setForcedButtons(0);
        // The Game Over (and a Continue or a load) ends it: HP comes back.
        if (inWorld && hp > 0)
        {
            if (st.control == 0 && t - g_wipedAt > 3.0)
            {
                g_wiped = false;
                g_diedLast = false;
                g_wentDown = false;
                g_letDie = false;
                kh2input::setGameBlocked(false);
                std::printf("[downed] the party is back\n");
                std::fflush(stdout);
            }
            return;
        }
        // The host's Game Over: its own choice there.
        kh2input::setGameBlocked(false);
        return;
    }
    // We died as the last one standing: the game's own Game Over is on.
    if (g_diedLast.exchange(false))
    {
        g_letDie = true;
        g_wiped = true;
        g_wipedAt = now();
        std::printf("[downed] everyone is down: Game Over\n");
        std::fflush(stdout);
        kh2pgs::toast("Everyone is down", 4.0);
        return;
    }
    if (!g_downed)
    {
        if (g_wentDown.load())
        {
            g_downed = true;
            g_downedAt = now();
            g_eventSince = -1;
            kh2input::setGameBlocked(true);
            fall(rdram);
            std::printf("[downed] you are down: a partner can heal you\n");
            std::fflush(stdout);
            kh2pgs::toast("You are down! A partner can heal you (Cure, a potion)", 5.0);
        }
        return;
    }
    // The lock is on the player's own control only. With the game's control
    // elsewhere (a cutscene, a mission's ending and its reward prompts, a
    // room loading) the pad is the player's: a downed host could not confirm
    // the mission's rewards, and everyone waited on those prompts for good.
    const bool playing = inWorld && st.control == 0;
    kh2input::setGameBlocked(playing);
    if (!playing)
    {
        // An event that has taken over ends the fight for the downed too,
        // as it does for the game's own fallen party members: up with 1 HP
        // (lying "dead" through the story's scenes is not a state it knows).
        if (g_eventSince < 0)
            g_eventSince = now();
        else if (now() - g_eventSince > 1.0)
        {
            // (A client waiting on the host's Game Over: this is its room
            // loading again behind the host's Continue.)
            if (g_wiped)
                fullHp();
            else if (hp <= 0)
                wr<int32_t>(rdram, slot(), 1);
            standUp(g_wiped ? "the host continued" : "the fight is over");
            g_wiped = false;
            g_eventSince = -1;
        }
        return;
    }
    g_eventSince = -1;
    if (hp > 0)
    {
        standUp("a partner healed you");
        return;
    }
    // Everyone down: the Game Over (the host's game; the others wait).
    if (!client && present > 0 && standing == 0)
    {
        g_wiped = true;
        g_wipedAt = now();
        g_downed = false;
        std::printf("[downed] everyone is down: Game Over\n");
        std::fflush(stdout);
        kh2input::setGameBlocked(false);
        kh2pgs::toast("Everyone is down", 4.0);
        gameOver();
        return;
    }
    const uint32_t player = rd<uint32_t>(rdram, kh2state::addr::PlayerPtr);
    if (!player || player >= 0x02000000u)
        return;
    const uint32_t motion = player + kh2state::addr::ObjMotion;
    const uint32_t index = rd<uint32_t>(rdram, player + kh2state::addr::ObjMotionIndex);
    const bool noPose = rd<uint32_t>(rdram, motion + 0xC) == 0;
    if (noPose && index == kFallMotion && now() - g_lastFall > 1.0)
    {
        // The fall started but its data went (Roxas: the set has the id, not
        // the motion), which leaves the bind pose (arms out). Stand idle
        // instead, and stop falling.
        if (!g_noFall)
        {
            g_noFall = true;
            std::printf("[downed] no fall motion for this character: standing while down\n");
            std::fflush(stdout);
        }
        kh2guest::postCall({kFall, {motion, 0u}, {0.0f, 0.0f}});
        g_lastFall = now();
    }
    else if (!g_noFall && now() - g_lastFall > 2.0 && index != kFallMotion)
        fall(rdram);
}
} // namespace kh2downed
