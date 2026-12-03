// Downed, not dead: in a session, a player whose HP runs out goes down
// instead of getting the Game Over, and the others can bring them back.
//
//  - The game's "the player has died" (FUN_001D0D60, where the Game Over
//    starts) is ours while another player in the session still stands: the
//    player stays at 0 HP and goes down instead: their controls lock (the
//    camera stays free), their character plays its fall (motion 0x36, as
//    YS::SORA::_OVR__dead), and the others are told.
//  - A partner who heals them (Cure, a potion, anything that heals a party
//    member: partners.h sends it as a heal) brings them back with that HP.
//    Nothing else does.
//  - When every player in the session is down, the host's game runs the
//    death it kept back (the Game Over; in a mission its failure). The
//    clients' games run none: they stay down, follow the host's jump when it
//    continues (coop.cpp follows an intent for the same room then), and get
//    up with full HP.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

class PS2Runtime;

namespace kh2downed
{
bool install(PS2Runtime &runtime);
struct Other
{
    std::string name;
    bool present = false; // in the session (their game is sending; also while it loads a room)
    bool downed = false;
    bool host = false; // the session's host
};

// Once per host-loop iteration. `session`: in a session with at least one
// other player. Returns what happened, for the others (log lines / toasts).
void tick(uint8_t *rdram, bool session, const std::vector<Other> &others);
// This player is down now (sent to the others in the player state flags).
bool downed();
// The same, for the game's thread (enemies do not go for a downed player
// while another stands: enemies.cpp).
bool downNow();
// Forget everything (session over).
void reset(uint8_t *rdram);
// A partner's heal while we are down: back up with that HP (true: taken).
bool revive(uint8_t *rdram, int32_t hp);
// Everyone was down and the Game Over is under way in this game.
bool wiped();

} // namespace kh2downed
