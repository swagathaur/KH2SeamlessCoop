#include "grants.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>

#include "game_state.h"
#include "guest_call.h"
#include "hle_call.h"
#include "story.h"
#include "ps2_runtime.h"

namespace kh2grants
{
namespace
{
constexpr uint32_t kSave = 0x0032BB30u;
constexpr uint32_t kSetFlag = 0x00181178u;     // YS::PROGRESS::SetFlag(int)
constexpr uint32_t kTrapSetFlag = 0x0016DC68u; // YS::trap_progress_set_flag(BD_VALUE*): jumps into it
constexpr uint32_t kProgress = kSave + 0x1C90u; // 32 bytes of flags a world (flag >> 10), bit flag & 0x3FF
constexpr uint32_t kBonusUp = 0x001C0890u;     // YS::BONUSLEVEL::Up(int)
constexpr uint32_t kTrapBonusUp = 0x0018FF78u; // YS::trap_bonuslevel_up(BD_VALUE*): jumps into it
constexpr uint32_t kBonusHad = kSave + 0x3704u; // a bit a bonus level: had it
constexpr uint32_t kGetEvent = 0x001A8438u;    // YS::TREASURE::TABLE::get_event() (this: the entry)
constexpr uint32_t kTreasureTable = 0x01C6CB98u; // -> {u16, u16 count, entries of 0xC: id u16, item u16, type u8 (1: event)...}

PS2Runtime::RecompiledFunction g_setFlag = nullptr, g_trapSetFlag = nullptr, g_bonusUp = nullptr,
                               g_trapBonusUp = nullptr, g_getEvent = nullptr;
std::atomic<int> g_role{0};
std::atomic<bool> g_signalling{false}; // (the host's signal being set off here)
std::atomic<bool> g_quiet{false};
std::atomic<bool> g_applying{false}; // (a host's grant being made here: the hooks let it through)
std::mutex g_mutex;
std::vector<Grant> g_out;                        // host: to send
std::set<std::pair<uint8_t, uint32_t>> g_noted;  // host: said already (a trap and its function both pass here)
std::set<std::pair<uint8_t, uint32_t>> g_ours;   // client: calls this game made itself
std::set<std::pair<uint8_t, uint32_t>> g_hosts;  // client: the host's, made (or to make) here
// The room's event records (FUN_00198BD0 finds one by its signal and key):
// 16 of 0x58 at 0x01C61B48, signal +0 (-1: free), key +4 (-1: any).
constexpr uint32_t kRecords = 0x01C61B48u, kRecordSize = 0x58u, kRecordCount = 16;
constexpr uint32_t kFireRecord = 0x00198CB8u; // FUN_00198CB8(signal, key): its record's end and scene
PS2Runtime::RecompiledFunction g_fireRecord = nullptr;
struct Pending
{
    bool valid = false;
    Grant g;
    double at = 0;
};
Pending g_signal; // client: the host's signal, until it can be set off here
double now()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}
const bool g_log = [] {
    const char *e = std::getenv("KH2_GRANT_LOG");
    return e && *e == '1';
}();

template <typename T> T rd(const uint8_t *ram, uint32_t a)
{
    T v;
    std::memcpy(&v, ram + (a & 0x01FFFFFFu), sizeof(T));
    return v;
}
bool inRam(uint32_t a) { return a >= 0x00100000u && a < 0x02000000u; }
bool flagSet(const uint8_t *ram, uint32_t flag)
{
    const uint32_t a = kProgress + (flag >> 10) * 32 + ((flag & 0x3FF) >> 5) * 4;
    return a + 4 <= kSave + 0x2440u && (rd<uint32_t>(ram, a) >> (flag & 31)) & 1;
}
bool bonusHad(const uint8_t *ram, uint32_t id)
{
    return id < 256 && (rd<uint32_t>(ram, kBonusHad + (id >> 5) * 4) >> (id & 31)) & 1;
}
const char *name(uint8_t kind)
{
    return kind == Flag ? "progress flag" : kind == Bonus ? "bonus level" : kind == EventItem ? "event item" :
           kind == Signal ? "signal" : "?";
}
bool hasRecord(const uint8_t *ram, int32_t signal, int32_t key)
{
    for (uint32_t i = 0; i < kRecordCount; ++i)
    {
        const uint32_t r = kRecords + i * kRecordSize;
        const int32_t k = rd<int32_t>(ram, r + 4);
        if (rd<int32_t>(ram, r) == signal && (k == key || k < 0 || key < 0))
            return true;
    }
    return false;
}

// A grant our game is about to make. False: leave it out (a client's, made
// for the host already).
bool note(const uint8_t *rdram, uint8_t kind, uint32_t id)
{
    const int role = g_role.load();
    if (g_log)
    {
        std::printf("[grants] our game: %s %u (role %d%s)\n", name(kind), id, role, g_applying.load() ? ", the host's" : "");
        std::fflush(stdout);
    }
    if (role == 0 || g_applying.load() || g_quiet.load())
        return true;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (role == 1)
    {
        // (Only what is new: a flag set again, a bonus level had, give nothing.)
        const bool had = kind == Flag ? flagSet(rdram, id) : kind == Bonus ? bonusHad(rdram, id) : false;
        if (!had && (kind == EventItem || g_noted.insert({kind, id}).second))
        {
            g_out.push_back({kind, id});
            std::printf("[grants] %s %u: the others get it too\n", name(kind), id);
            std::fflush(stdout);
        }
        return true;
    }
    // A client's own game. An event's item the host's game gave us already
    // is not given again; anything else runs (a flag set twice or a bonus
    // level had gives nothing more).
    if (kind == EventItem && g_hosts.count({kind, id}))
    {
        std::printf("[grants] event item %u: comes with the host's game\n", id);
        std::fflush(stdout);
        return false;
    }
    g_ours.insert({kind, id});
    return true;
}

void setFlagHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    note(rdram, Flag, getRegU32(ctx, 4));
    kh2::callOriginal(g_setFlag, rdram, ctx, runtime);
}
void trapSetFlagHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t v = getRegU32(ctx, 4);
    if (inRam(v))
        note(rdram, Flag, rd<uint32_t>(rdram, v));
    kh2::callOriginal(g_trapSetFlag, rdram, ctx, runtime);
}
void bonusUpHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    note(rdram, Bonus, getRegU32(ctx, 4));
    kh2::callOriginal(g_bonusUp, rdram, ctx, runtime);
}
void trapBonusUpHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t v = getRegU32(ctx, 4);
    if (inRam(v))
        note(rdram, Bonus, rd<uint32_t>(rdram, v));
    kh2::callOriginal(g_trapBonusUp, rdram, ctx, runtime);
}
void getEventHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t entry = getRegU32(ctx, 4);
    if (inRam(entry) && !note(rdram, EventItem, rd<uint16_t>(rdram, entry)))
    {
        setReturnU32(ctx, 0);
        ctx->pc = getRegU32(ctx, 31);
        return;
    }
    kh2::callOriginal(g_getEvent, rdram, ctx, runtime);
}

// A signal with a record waiting for it in this room's event program.
void fireRecordHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const int32_t signal = int32_t(getRegU32(ctx, 4));
    uint32_t key = getRegU32(ctx, 5);
    const int role = g_role.load();
    // (Not the room's own start, signal 0: every game has that on its way in.)
    if (role != 0 && signal > 0 && !g_signalling.load() && hasRecord(rdram, signal, int32_t(key)))
    {
        if (key >= 0x00010000u)
            key = 0xFFFFFFFFu; // (an object of this game's: any record of the signal)
        const kh2state::State st = kh2state::read(rdram);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (role == 1)
        {
            Grant g;
            g.kind = Signal;
            g.id = uint32_t(signal);
            g.arg = key;
            g.world = st.now.world;
            g.room = st.now.room;
            g.event = st.now.event;
            g_out.push_back(g);
            std::printf("[grants] signal %d set off the room's event (%02X-%02X event %u): the others' too\n", signal,
                        g.world, g.room, unsigned(g.event));
        }
        else if (g_signal.valid && g_signal.g.id == uint32_t(signal))
        {
            g_signal.valid = false; // (our own game got there)
            std::printf("[grants] signal %d: our own game set it off\n", signal);
        }
        std::fflush(stdout);
    }
    kh2::callOriginal(g_fireRecord, rdram, ctx, runtime);
}

// Diagnostics (KH2_GRANT_LOG=1): an event's end record applied (FUN_00198EE8)
// and every item given (FUN_001A3188(item, count, ...)).
PS2Runtime::RecompiledFunction g_eventEnd = nullptr, g_itemGet = nullptr;
void eventEndHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    const uint32_t r = getRegU32(ctx, 4);
    if (inRam(r))
        std::printf("[grants] event end record %08X: event %d/%d flag %d menu %d items %d (from %08X)\n", r,
                    rd<int32_t>(rdram, r), rd<int32_t>(rdram, r + 4), rd<int32_t>(rdram, r + 8),
                    rd<int32_t>(rdram, r + 0xC), rd<int32_t>(rdram, r + 0x18), getRegU32(ctx, 31));
    std::fflush(stdout);
    kh2::callOriginal(g_eventEnd, rdram, ctx, runtime);
}
void itemGetHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
{
    std::printf("[grants] item %u x%u given (from %08X)\n", getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 31));
    std::fflush(stdout);
    kh2::callOriginal(g_itemGet, rdram, ctx, runtime);
}

// The treasure table's event entry of an id (as FUN_001A8258), or 0.
uint32_t eventEntry(const uint8_t *rdram, uint32_t id)
{
    const uint32_t table = rd<uint32_t>(rdram, kTreasureTable);
    if (!inRam(table))
        return 0;
    const uint32_t count = rd<uint16_t>(rdram, table + 2);
    for (uint32_t i = 0; i < count && i < 4096; ++i)
    {
        const uint32_t e = table + 4 + i * 0xC;
        if (rd<uint8_t>(rdram, e + 4) == 1 && rd<uint16_t>(rdram, e) == id)
            return e;
    }
    return 0;
}

bool hook(PS2Runtime &runtime, uint32_t address, PS2Runtime::RecompiledFunction &original,
          PS2Runtime::RecompiledFunction replacement, const char *what)
{
    original = runtime.lookupFunction(address);
    if (original && runtime.replaceFunction(address, replacement))
        return true;
    std::fprintf(stderr, "[grants] could not hook %s (0x%08X)\n", what, address);
    original = nullptr;
    return false;
}
} // namespace

bool install(PS2Runtime &runtime)
{
    bool ok = hook(runtime, kSetFlag, g_setFlag, &setFlagHook, "PROGRESS::SetFlag");
    ok = hook(runtime, kTrapSetFlag, g_trapSetFlag, &trapSetFlagHook, "trap_progress_set_flag") && ok;
    ok = hook(runtime, kBonusUp, g_bonusUp, &bonusUpHook, "BONUSLEVEL::Up") && ok;
    ok = hook(runtime, kTrapBonusUp, g_trapBonusUp, &trapBonusUpHook, "trap_bonuslevel_up") && ok;
    ok = hook(runtime, kGetEvent, g_getEvent, &getEventHook, "TREASURE::TABLE::get_event") && ok;
    ok = hook(runtime, kFireRecord, g_fireRecord, &fireRecordHook, "the event record's signal") && ok;
    if (g_log)
    {
        hook(runtime, 0x00198EE8u, g_eventEnd, &eventEndHook, "the event end record");
        hook(runtime, 0x001A3188u, g_itemGet, &itemGetHook, "the item get");
    }
    return ok;
}

void setQuiet(bool on) { g_quiet = on; }

void setRole(int role)
{
    if (g_role.exchange(role) == role)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_out.clear();
    g_noted.clear();
    g_ours.clear();
    g_hosts.clear();
    g_signal.valid = false;
}

std::vector<Grant> takeGranted()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<Grant> out;
    out.swap(g_out);
    return out;
}

void onHostGrant(uint8_t *rdram, const Grant &grant)
{
    const uint8_t kind = grant.kind;
    const uint32_t id = grant.id;
    if (g_role.load() != 2 || kind < Flag || kind > Signal)
        return;
    if (kind == Flag)
        kh2story::onHostFlag(id); // (our own story gets it too: before the running one's call below)
    if (kind == Signal)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_signal.valid = true;
        g_signal.g = grant;
        g_signal.at = now();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // (Our own game made this call already: its flag program has run,
        // its item is here. Or the host's came twice.)
        if (!g_hosts.insert({kind, id}).second || (kind != Bonus && g_ours.count({kind, id})))
        {
            std::printf("[grants] the host's %s %u: ours already\n", name(kind), id);
            std::fflush(stdout);
            return;
        }
    }
    if (kind == Bonus && bonusHad(rdram, id))
    {
        std::printf("[grants] the host's bonus level %u: had already\n", id);
        std::fflush(stdout);
        return;
    }
    std::printf("[grants] the host's %s %u: made here too\n", name(kind), id);
    std::fflush(stdout);
    kh2guest::post([kind, id](const kh2guest::Env &env, uint32_t, bool first) -> std::optional<kh2guest::Call> {
        if (!first)
        {
            g_applying = false;
            return std::nullopt;
        }
        if (g_role.load() != 2)
            return std::nullopt; // (the session ended meanwhile)
        if (kind == Flag)
        {
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (g_ours.count({kind, id}))
                    return std::nullopt; // (our own game set it meanwhile: its program has run)
            }
            g_applying = true;
            return kh2guest::Call{kSetFlag, {id}, {}};
        }
        if (kind == Bonus)
        {
            if (bonusHad(env.rdram, id))
                return std::nullopt; // (our own game got there first)
            g_applying = true;
            return kh2guest::Call{kBonusUp, {id}, {}};
        }
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_ours.count({kind, id}))
                return std::nullopt; // (our own game gave it meanwhile)
        }
        const uint32_t entry = eventEntry(env.rdram, id);
        if (!entry)
        {
            std::printf("[grants] event item %u is not in the treasure table\n", id);
            std::fflush(stdout);
            return std::nullopt;
        }
        g_applying = true;
        return kh2guest::Call{kGetEvent, {entry}, {}};
    });
}

void clientTick(uint8_t *rdram)
{
    Grant g;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_signal.valid)
            return;
        if (g_role.load() != 2 || now() - g_signal.at > 15.0)
        {
            g_signal.valid = false;
            return;
        }
        // In the host's room and event program, free to move (in a scene of
        // our own, its end sets the next one off itself), the record there.
        const kh2state::State st = kh2state::read(rdram);
        g = g_signal.g;
        if (st.now.world != g.world || st.now.room != g.room || st.now.event != g.event || st.control != 0 ||
            !st.player.valid || rd<uint32_t>(rdram, kh2state::addr::MapJumpTask) != 0 ||
            !hasRecord(rdram, int32_t(g.id), int32_t(g.arg)))
            return;
        g_signal.valid = false;
    }
    std::printf("[grants] the host's signal %u: set off here too\n", g.id);
    std::fflush(stdout);
    kh2guest::post([g](const kh2guest::Env &env, uint32_t, bool first) -> std::optional<kh2guest::Call> {
        if (!first)
        {
            g_signalling = false;
            return std::nullopt;
        }
        const kh2state::State st = kh2state::read(env.rdram);
        if (g_role.load() != 2 || st.now.world != g.world || st.now.room != g.room || st.now.event != g.event ||
            !hasRecord(env.rdram, int32_t(g.id), int32_t(g.arg)))
            return std::nullopt;
        // (Its flag and items are our game's own calls from here, told from
        // the host's grants of them as any others.)
        g_signalling = true;
        return kh2guest::Call{kFireRecord, {g.id, g.arg}, {}};
    });
}
} // namespace kh2grants
