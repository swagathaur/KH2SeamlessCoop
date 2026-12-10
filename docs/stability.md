# Co-op stability testing

Tools (all in `tools/live`, driving headless games through ctl files):

- `soak.sh SECONDS "GAMES"`: random play: the host to random rooms in
  twelve worlds (also with `SOAK_MINWAIT=20`: before the last load is
  done), drives and reverts (`ctl drive N`, refused as the game's Drive
  command would), damage (`ctl hurt N`), attacks, the pause menu, room
  changes while someone drives, and with `SOAK_KINDS=9` kills and restarts
  of the other games. It stops at the first null call, thread death, pure
  virtual call, dropped job, hang, a game not answering, or a player apart
  from the host for four steps (`health.sh`).
- `churn.sh kill|start GAME`: one game of a running session killed, or
  started again (it rejoins).
- `wipe.sh HOSTFORM CLIENTFORM`: everyone down, the Game Over, Continue.
- `formtest.sh`, `doortime.sh`, `doortrio.sh`: drive forms and room
  changes (see room-changes.md). `mem.sh`: the games' memory.

## What was run (Nov 13)

About 440 soak steps (most with three players), 10 kills and rejoins
(clients and the host, mid-door, mid-drive, in forms), door spam (a jump
every 5-45 frames, with drives and pause menus between), Game Overs in
base form and in drive forms with Continue and Load Game, two players
down while the third changes rooms, spells cast by everyone through room
changes, a Gummi mission with three players (two in drive forms before
it), the host leaving the session mid-mission, and a save test on a
client playing in the host's story. Memory stayed flat (about 2.9 GB each).

## Found and fixed

- The menu showed the place holder's own record under the other player's
  name (Donald's level, stats, equipment and abilities) with avatars on
  (Dec 10): the record sync was only run for the older stand-in mode. The
  other players' save records now fill the party places they hold
  (kh2partner::syncPlaces): armour, accessories, items, abilities and
  stats; their level while the menu is open (the record's own is back when
  it closes: a level written there for good levelled the place holder up
  with every EXP gain). Seen with two games: Status and Items and
  Abilities of "Client" on the host show the client's level 12, AP 49,
  resistances, Champion Belt, Silver Ring, Potions and Sora's abilities.
  The weapon row and Strength and Defense were still the place holder's
  (Mage's Staff, 7 and 11 against the client's 10 and 10): the battle stats
  are worked out by each game from the character's own level curve, so
  every player now sends its own sheet's stats after its loadout and they
  are written into the place's sheet; the Keyblade's item id is in the
  record while the menu is open only, like the level. Seen with two games:
  "Client" on the host reads One-Winged Angel, Strength 10, Magic 13,
  Defense 10, as the client's own Status page; after the menu and a room
  change the place holder still has its staff and the avatar its Keyblade.
  "Next LV" is still worked out on the place holder's curve (left as is).
  Both players need this build: an older game sends no stats.
  The undo of changes made here is the older mode's code, not run again.
- Every Sora on a screen held that screen's player's Keyblade (Dec 10).
  A Sora look's Keyblade entry comes from our own save
  (YS::OBJENTRY::get_weapon_entry, 0x0016F6A0: Kingdom Key is entry 0067,
  One-Winged Angel 076A, each its own objentry). While an avatar's look is
  read (kh2formcache, now also for the base look when their Keyblade is
  not ours) and while it is made (kh2puppets::spawnAt), that function now
  answers with the entry the other player's game holds (already sent as
  their weapon; now their main one, as the same function gives it there).
  A change of their Keyblade makes their avatar again. Tested with two
  games: each screen shows its own Keyblade on its player and the other's
  on the avatar (seen in attacks), also with the avatar in Valor Form (its
  form Keyblade and their main one), through room changes and the pause
  menu.
- Two avatars of one player after the host's Continue (Dec 10: "our old
  models were in the room", then a crash on leaving it). An avatar asked
  for just before the Continue loaded the room again answered while the
  next asking was under way, and its answer ended that wait: a third was
  asked for, and both the second and third were made. Only the latest
  asking's answer ends the wait now; an earlier one's avatar goes.
  Reproduced with two games (Beast's Castle 05-00, wipe, Continue), then
  run twice and the room left: one avatar each, no error.
- A freeze when the host changed Keyblades in the menu with a partner
  who had the same Keyblade out (Dec 10). The game reads the new
  Keyblade's model and motion files into the place of the old ones; the
  partner's avatar's Keyblade is made from the same files, and its update
  then took a bone number from the new file's bytes: reads of memory that
  is not there (0x0011D47C, 0x0011D6FC) in a loop that did not end. The
  avatar was already made again when this is seen (cacheFreeHook), but as
  a job, a frame or more too late. Its Keyblade is now marked as going
  (+0x108, 0x10000000) in the hook itself, so it is not updated again.
  Reproduced with two games (Items > Sora > weapon, Kingdom Key and
  One-Winged Angel), then four changes back and forth: one remake each, no
  bad access, no null call. (KH2_WEAPON_FREE_LOG=1 logs every weapon file
  let go of.)
- A blank (blue) screen for good in every game of the session when a
  mission ended (Dec 8: Land of Dragons, the summit, MU07_MS106, with
  cutscenes skipped automatically). Our skip sets the game's kick byte
  (0x00352770) as its own Skip Scene does; the game clears it only when an
  area starts over, and its area loop reads it every frame: set, with a
  mission there, it ends the area to load it again (how a mission's
  skipped scene gets to its fight). Skipping a mission's ending left it
  set, and the area after it was ended every few frames (the room's set-up
  ran about 20 times a second, ~2300 times in the session's log). The
  kick is now taken back when the skipped scene is over. Reproduced with
  two games (LIVE_EXTRA=--skip-cutscenes), then run again: the ending goes
  on to the story's scene and its "Party Members have been switched" menu.
  That menu is closed with Start only, which a client's pad did not give
  the game during a scene (Start is the scene's skip menu there, the
  host's to use): Start is the game's again while a menu is up.
- Downed players (Dec 3, rewritten). Going down relied on a minimum HP of
  1 and a check of the HP each frame: a hit on a player at 1 HP still ran
  the game's death, so anyone who died got the Game Over at once, their
  avatar went from the others' games, and a heal on it there did nothing.
  Now the game's "the player has died" (FUN_001D0D60) is ours while
  another player stands: the player stays at 0 HP in the game's "dead"
  action (lying down, also on the others' screens), their controls lock,
  enemies go for the others, and only a partner's heal brings them back
  (with that HP). When everyone is down each game runs the death it kept
  back (so a mission fails its own way, a Drive form reverts first). At
  the Game Over a client's game takes no choice of its own: when the
  host's game is back from its Continue, the client's confirms its own
  Continue. Tested (Hollow Bastion 04-09, Shadows): down by real hits,
  healed by the other; host down, healed by the client; both down, the
  host's Continue brings both to the room's entrance with full HP (a
  client's own press at the Game Over does nothing); the same down and
  wiped in Valor Form; leaving a session while down (up with 1 HP: a Game
  Over then ran into the way back to one's own story, a black screen);
  dying alone after leaving is the game's own Game Over.
  Dec 3, later: the lock on a downed player's pad held through a
  mission's ending, so a downed host could not confirm the reward prompts
  and everyone waited there (and with avatars away for the ending, the
  others no longer had them in their item menu). The lock is now only on
  the player's own control; an event taking over (cutscene, mission
  ending, room change) stands a downed player up with 1 HP. A Hi-Potion
  used on the downed host from the client's item menu revives them
  (tested through the menu).
  Dec 3, third: in a room made for the player alone (the gate mission
  HB08_MS102: the player and Leon) the other player had no party gauge
  and was not in the item menu's party list at all, so a downed player
  there could not be healed. The room's spawn list has no party member
  for the avatar's place. The place holder (FRIEND_1/2) is now made once
  such a room has settled (kh2partner::makePlace), put on the avatar's
  sheet (made late it took a sheet of its own: a potion on it healed
  nobody), and sent off for a scene or the mission's ending (its motion
  was read from memory the ending takes back: bad accesses and null
  calls). Tested in that mission: gauge and menu entry on both games, a
  Hi-Potion from the client's menu revives the downed host, the pause
  menu opens and closes, the mission completes with the host down (up
  with 1 HP, prompts confirmed) and its ending runs with no bad access.
  Dec 3, fourth: after a party wipe the client did not come back with the
  host's Continue. The client ran a Game Over of its own and was to
  confirm it when the host's game was back, but that Game Over is a scene
  to the skip sync (skipped "with the host") and a menu to the follow
  (closed "the host is moving on"), and with no player the follow never
  ran: the client was left dead in the room. A client's game now runs no
  Game Over in a session: it only ever goes down, waits while the host's
  Game Over is up, follows the host's jump when it continues (also when it
  is the same room) and gets up there with full HP and MP. Also: a downed
  player took the HP orbs of enemies killed beside them and came back by
  themselves, 1 HP at a time (orbs do nothing for a downed player now).
  Tested: wipe and Continue in Hollow Bastion 04-09 (same room; the host
  pressing Start at its Game Over first) and in the gate mission (the
  Continue lands in 04-01: the client follows there).
  Not covered: the Tinker Bell and Mickey rescues are skipped while a
  partner stands (the player goes down instead); "Load Game" chosen by
  the host at the Game Over (clients wait at theirs); a mission failed by
  a wipe (the two missions on the test saves end by script before 0 HP).
- A party wipe at 0 HP set by something other than a hit never reached
  the Game Over (both stood at 0 HP).
- A player loading a room counted as gone for the downed rules (a wrong
  Game Over with someone standing; no protection while others loaded).
- The party places left out for avatars were recorded across save swaps
  (the shared story, a loaded save): the wrong party went into a save.
- A client saving in the host's story wrote the host's party places into
  its own save.
- A menu a scene puts up on a client ("Party Members have been switched"
  after Roxas becomes Sora) was closed by the client following the host's
  next room (the host's game queues that jump under its own menu): the
  menu lost its cursor and took no buttons. A scene's menu is now the
  player's to close; only the pause menu is closed for them.
- A client's copies of the host's enemies were made from a blank spawn
  record: enemies whose arguments choose what they are (TT36_WORK_FIGURE's
  N_EX610_BTL2) came without a battle sheet, never followed or killed (the
  host's later waves missing on the client). Copies are made from the
  room's own record of that serial now; a serial that leaves the host's
  list and comes back is taken as a new enemy.
- Shadows stayed flat and could not be hit on clients. What a Shadow's own
  script does as it sinks into the floor and rises (its scale, the object's
  +0x30, and state bits in +0x108) never reached a client's copy, whose
  script does not run; a wait after spawning only let the first rise
  finish, and not when it took longer (a mission's opening). The host now
  sends each enemy's scale and state bits with its motion and the copies
  take them; the wait is gone.
- Enemy spawns in co-op. A room's spawn triggers only looked at the
  host's own player, a client's own trigger spawns were dropped, and a
  client's copies were built by hand one at a time after a wait. Now: the
  host's spawn areas (type 2 groups, FUN_0019A048's area test) count any
  player in the room as the player, so whoever walks in sets the host's
  spawn off; a client makes each of the host's enemies from its own spawn
  record of it the game's way (FUN_00199890) as soon as the host has it,
  far away or in a scene; and an enemy only a client has is asked of the
  host (SpawnRequest) instead of being taken away.
- Enemies only knew the host's player. Each enemy keeps "its player"
  twice: a target of its own (object +0x9F4, set as it is made) and the
  object its script got from the "player" trap as it started, kept in the
  script's VM for good. On the host both are kept on the nearest player,
  ours or another player's avatar (enemies.cpp, aimAtNearest and the
  script traps around it), and the scripts' off-screen test answers "on
  screen" while others are in the room. A hit on an avatar takes no HP in
  this game (it died here as a player otherwise: a Game Over on the host).
- An avatar was made again, over and over, when a townsperson's model was
  let go as a fight began: its Keyblade's flag bytes (0x01000101) passed
  for a pointer into that file.

- Dusks (M_EX990) that appeared next to a client with the host far away
  left and were made again about once a second. Each action of an enemy's
  script is its own thread, and a thread asks for "the player" (trap
  0x171068) to measure how far away he is: a Dusk leaves when he is far. On
  the host the answer is now the player nearest to the asking enemy (the
  thread's object, VM +0x38). KH2_TRAP_LOG=<serial> traces a script's
  traps; with KH2_TRAP_RAW=<lines>, the threads not yet known by owner too.

- A drive or a revert by another player in a fight froze the game (the
  picture still, the music going on). Each frame the game updates and then
  poses every object, a held one (a Keyblade in hand: only in a fight)
  only after its holder, going round until all are done (FUN_001B9670,
  FUN_001B99D0). Three ways it never got done: an avatar torn down "as an
  object" left its Keyblade behind, held by an object that was gone (now
  the Keyblade lets go and leaves with it, avatars.cpp teardownHook); a
  base avatar kept aside is not posed, and its Keyblade waited for it (it
  no longer waits for a holder that is not on the frame's list); and an
  object taken off that list while not on it (FUN_00320468 looked for it
  for ever; now a no-op, logged as "is not on it").

- A player's own character went (no player, no HUD of its own; the other
  player's gauge stayed) and its game did nothing queued from then on (no
  room change, no avatar): another player's avatar was made again in a
  fight (its Keyblade's files went as we reverted from a form), the
  avatar's leave cleared the game's player pointers, ours too, and the
  job's next step, which puts them back, was only run "at the player":
  with no player pointer it never ran. A job part way now goes on at the
  object it started at (puppets.cpp buildMatrixHook, kh2guest::busy).
  Seen once here before the change (all of kPlayerRefs at 0); not caught
  again after it: the avatar's remake did not come in two more tries.

- The host could do nothing but turn the camera after a drive or a revert
  in a fight (a lock-on that stayed, no commands). Cause: enemies.cpp
  pointScript (Dec 1, with the nearest-player targeting) went through raw
  memory around a script thread it had noted earlier (from up to 0x4000
  bytes before it to 0x400 past it) and made every word that was our
  player's address the other player's avatar. That thread was long over,
  its memory reused: our own player's script threads became the avatar's
  (VM +0x38), so as they ended the avatar was counted off (+0x488, down to
  -2) and our player never was. An object that is counted on is never
  destroyed (FUN_00198510), and our form change waits for the old player
  to be gone (FUN_001B65E0 goes round on FUN_001BA028): it never ended.
  The same rewriting put the avatar where our player belonged elsewhere
  (effects' object, a form change asked for the avatar). pointScript no
  longer writes anything: what a thread asks for is answered per thread
  (trapGetPlayerHook). 9 drive/revert cycles in the Dusk fight with the
  other player attacking: all over, counts at 0 (it stuck within 2-6
  cycles before). "is still going after a second" in the log names what
  holds an object that should be gone, should it happen again.
- An avatar we removed was torn down as THE player (every player pointer
  cleared, the player's camera and lock-on state reset: ours). A
  party-class object's leave (vtable +0x20, FUN_001D0CE8) jumps to the
  player teardown (0x00178280), and the recompiled function makes that
  jump as a plain call of the original (generated/main/..._0x1d0ce8.cpp),
  not through the table of replaced functions: teardownHook, which tears
  an avatar down as a plain object, was never reached from there. The
  pointers were put back afterwards, the rest was not; before the put-back
  could always run (see above) the player was gone for good. An avatar's
  leave goes to teardownHook now (avatars.cpp partyLeaveHook). Any other
  hook on a function that is only reached by a jump inside recompiled
  code has the same blind spot.

- The freeze at the start of the Hollow Bastion Dusk fight as the other
  player drove (picture still, music on) was pointScript too: with
  KH2_POINT_SCRIPTS=1 (its old behaviour) it came back in one of two tries
  (scratch/startdrive.sh), and the [stall] report showed the game's motion
  list as one object, the avatar, whose next (+0x8B8) was itself: that
  word had been our player's address (the next one on the list) and was
  rewritten to the avatar. Two tries without it: no stall.
  `[stall]` lines (puppets.cpp watchStall) say where the game's main
  thread is and which objects it waits on when it has not gone through
  its objects for 4 s (a pause menu prints them too).

## Not covered

Summons through the command menu (the menu's cursor is hard to drive
blind); summons were tested when they were added.
