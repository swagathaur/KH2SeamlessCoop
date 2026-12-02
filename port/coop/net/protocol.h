// Co-op wire format. Little-endian, no padding; every packet starts with the
// magic, protocol version and kind, so strangers' datagrams and other
// versions are dropped at the door.
//
//   Connect   game crc u32, nonce u32, name (u8 length + bytes), preferred id u8 (0 any)
//   Accept    player id u8, nonce u32, max players u8
//   Reject    reason u8
//   Data      sender u8, seq u16, ack flags u8 (1 = acks valid), ack u16,
//             ack bits u32, then messages:
//               type u8, length u16, body; types with kReliableBit set start
//               their body with a u16 reliable id
//
// Message bodies: PlayerState (writePlayerState), EnemyStates
// (writeEnemyStates; host only), Roster, GameEvent (origin u8, type u16,
// data; GameEventType below).
//   Disconnect sender u8
//   Punch      (nothing): hole punching, see nat.h
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace kh2net
{
constexpr uint16_t kMagic = 0x324B; // "K2" on the wire
constexpr uint8_t kProtocolVersion = 10;
constexpr size_t kMaxPacket = 1200; // stays under every path MTU
constexpr uint8_t kMaxPlayers = 3;
constexpr uint16_t kDefaultPort = 27552;

enum class PacketKind : uint8_t
{
    Connect = 1,
    Accept = 2,
    Reject = 3,
    Data = 4,
    Disconnect = 5,
    Punch = 6, // no body: opens the sender's router toward us (hole punching); ignored
};

enum class RejectReason : uint8_t
{
    Full = 1,
    WrongGame = 2,
    WrongVersion = 3,
};

constexpr uint8_t kReliableBit = 0x80;
enum class MsgType : uint8_t
{
    PlayerState = 1,                 // unreliable, newest wins
    Roster = 2 | kReliableBit,       // host -> clients: who is in the session
    GameEvent = 3 | kReliableBit,    // reliable, ordered, relayed by the host
    EnemyStates = 4,                 // unreliable, host -> clients, newest wins
};

// GameEvent types.
enum class GameEventType : uint16_t
{
    EnemyDamage = 1, // client -> host: world u8, room u8, serial i16, amount i32
    PartnerHeal = 2, // to everyone: target player u8, hp i32, mp i32 (your partner here healed you)
    Loadout = 3,     // to everyone: the sender's character save record (0x114 bytes)
    EnemyHit = 4,    // client -> host: world u8, room u8, serial i16, entry u16, DAMAGE (0x60), its attack parameters (0x80)
    StoryChunk = 5,  // host -> clients: the host's story (story.h), all of it or what changed
    Scene = 6,       // host -> clients: world u8, room u8, door u16, map u16, battle u16, event u16, cutscene u8
    SkipVote = 7,    // client -> host: this player asks to skip the cutscene playing
    EnemyScaling = 8, // host -> clients: enemy HP and damage per extra player (f32, f32), players (i32)
    MissionState = 10,  // host -> clients: its mission's timer, counts, gauges (mission.h)
    MissionFailed = 11, // host -> clients: its mission failed (ours fails with it)
    SkipIntent = 22,    // host -> clients: the host skips the cutscene playing: world u8, room u8, event u16 (all skip it)
    Grant = 23,         // host -> clients: its game granted this: kind u8, id u32, arg u32, world u8, room u8, event u16 (grants.h)
    SpawnRequest = 24,  // client -> host: an enemy of ours alone, for the host's game to make: world u8, room u8, serial i16, entry u16
    MissionComplete = 21, // host -> clients: its mission was completed: mission id u32, the complete's argument u32 (mission.h)
    SpellCast = 12,
    SpawnSeed = 14,     // host -> clients: world u8, room u8, seed u32: this room's random spawn picks (enemies.h)
    SpellsKnown = 13,   // to everyone: the sender's spell levels, 6 x u8 (spells.h)     // to everyone: world u8, room u8, command u16, combo u8 (the sender's player cast it)
    GummiSortie = 15,   // host -> clients: the Gummi mission it launched and its three ships (gummi.h)
    // 16: unused (was GummiTeeny: the host chooses every Teeny Ship)
    GummiShips = 17,    // host -> clients: its main ship and the piloted Teenies, every other frame (gummi.h)
    GummiPilot = 18,    // client -> host: the sender's Teeny: offset and shots (gummi.h)
    RoomIntent = 20,    // host -> clients: the host's map jump as it decides it: world u8, room u8, door u16, map u16, battle u16, event u16 (roomsync.h)
    GummiFlow = 19,     // host -> clients: retry (1) or leave (2, value 2 Gummi menu / 3 World Map) (gummi.h)
    EnemyKill = 9,    // host -> clients: as EnemyHit (the blow that killed one), then the attacker's player id u8 (0xFF: none)
};

// Where a player is and what they are doing, sent ~30 times a second.
struct PlayerState
{
    uint8_t origin = 0;   // player id
    uint32_t tick = 0;    // sender's frame counter
    uint8_t world = 0, room = 0;
    uint16_t door = 0;  // the entrance they came in by
    float pos[3] = {0, 0, 0};
    float rotY = 0;
    uint16_t model = 0; // objentry id of their character
    uint16_t anim = 0;  // motion index
    float animTime = 0;
    int32_t hp = 0, maxHp = 0;
    int32_t mp = 0, maxMp = 0;
    uint16_t weapon = 0; // objentry id of their weapon object
    uint8_t flags = 0;
    // What they ride (a skateboard: an object of the room attached to them),
    // known by its spawn serial in the room's data; -1 nothing.
    int16_t rideSerial = -1;
    uint16_t rideEntry = 0, rideJoint = 0, rideFlags = 0, rideMotion = 0;
    // Their summon while one is out (objentry id; 0 none), where it is, its
    // facing and its motion (summons.h shows it on the other machines).
    uint16_t summon = 0;
    float summonPos[3] = {0, 0, 0};
    float summonYaw = 0;
    uint16_t summonMotion = 0;
};

// The enemies in the host's room, sent ~20 times a second. Each is known by
// its spawn serial in the room's data (the same on every machine).
struct EnemyState
{
    int16_t serial = 0;
    uint16_t entry = 0; // objentry id
    float pos[3] = {0, 0, 0};
    float yaw = 0;
    uint16_t motion = 0;
    int32_t hp = 0, maxHp = 0;
    // The least HP its game lets it go to (the sheet's +8): a boss's script
    // raises it before a move it must live to make.
    int32_t minHp = 0;
    // Its "won't die from this hit" rules (status bits 0x200 never, 0x400
    // only to a finisher, 0x800 only to a finisher or the party; enemies.h),
    // which a boss's script sets: the clients' copies take them.
    uint16_t rules = 0;
    // What its own script has made of it, which its motion alone does not
    // show (a Shadow in the floor is flat and cannot be hit): its scale
    // (the object's +0x30, in 64ths; 255: more than fits, left alone) and
    // its state bits (the low half of +0x108). The clients' copies run no
    // script: they take both.
    uint8_t scale[3] = {64, 64, 64};
    uint16_t state = 0;
};
struct EnemyStates
{
    uint8_t origin = 0;
    uint32_t tick = 0;
    uint8_t world = 0, room = 0;
    std::vector<EnemyState> enemies; // at most kMaxEnemies
};
constexpr size_t kMaxEnemies = 32;

struct RosterEntry
{
    uint8_t id = 0;
    std::string name;
};

class ByteWriter
{
public:
    explicit ByteWriter(std::vector<uint8_t> &out) : m_out(out) {}
    void u8(uint8_t v) { m_out.push_back(v); }
    void u16(uint16_t v) { raw(&v, 2); }
    void u32(uint32_t v) { raw(&v, 4); }
    void i32(int32_t v) { raw(&v, 4); }
    void f32(float v) { raw(&v, 4); }
    void str(const std::string &s)
    {
        const size_t n = s.size() < 255 ? s.size() : 255;
        u8(static_cast<uint8_t>(n));
        raw(s.data(), n);
    }
    void raw(const void *p, size_t n)
    {
        const auto *b = static_cast<const uint8_t *>(p);
        m_out.insert(m_out.end(), b, b + n); // little-endian hosts only (x86, ARM)
    }
    size_t size() const { return m_out.size(); }

private:
    std::vector<uint8_t> &m_out;
};

class ByteReader
{
public:
    ByteReader(const uint8_t *p, size_t n) : m_p(p), m_end(p + n) {}
    bool ok() const { return m_ok; }
    size_t remaining() const { return size_t(m_end - m_p); }
    const uint8_t *cursor() const { return m_p; }
    uint8_t u8() { uint8_t v = 0; raw(&v, 1); return v; }
    uint16_t u16() { uint16_t v = 0; raw(&v, 2); return v; }
    uint32_t u32() { uint32_t v = 0; raw(&v, 4); return v; }
    int32_t i32() { int32_t v = 0; raw(&v, 4); return v; }
    float f32() { float v = 0; raw(&v, 4); return v; }
    std::string str()
    {
        const uint8_t n = u8();
        if (!m_ok || remaining() < n) { m_ok = false; return {}; }
        std::string s(reinterpret_cast<const char *>(m_p), n);
        m_p += n;
        return s;
    }
    void skip(size_t n)
    {
        if (remaining() < n) { m_ok = false; m_p = m_end; return; }
        m_p += n;
    }
    void raw(void *dst, size_t n)
    {
        if (remaining() < n) { m_ok = false; m_p = m_end; std::memset(dst, 0, n); return; }
        std::memcpy(dst, m_p, n);
        m_p += n;
    }

private:
    const uint8_t *m_p;
    const uint8_t *m_end;
    bool m_ok = true;
};

void writePlayerState(ByteWriter &w, const PlayerState &s);
bool readPlayerState(ByteReader &r, PlayerState &s);
void writeEnemyStates(ByteWriter &w, const EnemyStates &s);
bool readEnemyStates(ByteReader &r, EnemyStates &s);

// Sequence numbers wrap; a is newer than b.
inline bool seqNewer(uint16_t a, uint16_t b)
{
    return static_cast<int16_t>(static_cast<uint16_t>(a - b)) > 0;
}
} // namespace kh2net
