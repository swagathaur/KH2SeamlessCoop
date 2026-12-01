// What the story gives, in co-op: the host's game leads, as an intent.
//
// The story's rewards are not data the game keeps but things it does as an
// event ends: a progress flag set (YS::PROGRESS::SetFlag, which also runs
// the flag's own little program: rooms' programs, menu entries, the next
// flags), a bonus level (YS::BONUSLEVEL::Up: a drive form, more drive
// gauge, HP, an ability, as after a boss or a mission), and an event's
// items (the room program's "inventory": YS::TREASURE::TABLE::get_event,
// e.g. Valor Form from the three fairies). A client that follows the host
// (a skipped scene, the host's next room) often never runs that end itself:
// its flags came as bytes (story.h), its rewards not at all.
//
// So the host says what its game granted (Grant events), and each client
// makes the same call in its own game: the reward, its window and its
// unlocks come the game's own way. Nothing comes twice: a bonus level has
// its own "had it" bit in each player's save (+0x3704, not part of the
// shared story), and flags and event items are left out when this game
// made the same call itself this session (either order).
//
// The same goes for what sets a scene off inside a room (Signal below): the
// host talks to someone and its room's program plays a scene; ours plays it
// too, instead of standing in the room while the host watches.
//
// Chests are each player's own (their bits, save +0x23AC, are no part of
// the shared story either).
#pragma once

#include <cstdint>
#include <vector>

class PS2Runtime;

namespace kh2grants
{
enum Kind : uint8_t
{
    Flag = 1,      // YS::PROGRESS::SetFlag(id)
    Bonus = 2,     // YS::BONUSLEVEL::Up(id)
    EventItem = 3, // the treasure table's event entry `id`
    // A signal the room's event program was waiting for (FUN_00198CB8(id,
    // arg) found its record: its flag and items, then its scene or jump):
    // what the host set off (a talk, an examine) is set off here too, in
    // the same room and event program.
    Signal = 4,
};
struct Grant
{
    uint8_t kind = 0;
    uint32_t id = 0;
    uint32_t arg = 0;
    uint8_t world = 0, room = 0;
    uint16_t event = 0;
};
bool install(PS2Runtime &runtime);
// 0: on our own; 1: the host of a shared story; 2: a client in the host's.
void setRole(int role);
// Host: what our game granted since the last call.
std::vector<Grant> takeGranted();
// Client: the host's game granted this.
void onHostGrant(uint8_t *rdram, const Grant &g);
// Calls made while quiet are nobody's news (story.h setting a flag in a
// client's own story).
void setQuiet(bool on);
// Client, every tick: a signal of the host's still to set off here.
void clientTick(uint8_t *rdram);
} // namespace kh2grants
