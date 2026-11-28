# Ruleset 6

Server-side ruleset. Static library exporting `sim_ruleset6_export`. The body is `ruleset6/ruleset6.c`. `ecs.h` in that directory is the entity store. The hook table is `protocol/rulesets/ruleset_contract.h`. This library implements `load`, `apply`, `legal_actions`, and `save`. It does not redefine that struct.

The live store is one STR6 file. The cells section is MAP6 version 1. The entity section is OBJ6 version 1. The component bytes are `protocol/docs/architecture/ruleset6.md`. `world_gen` is copied from the cells header and is not changed. A cell write stores the current `sim_tick` in that cell's watermark. The published image is the whole world. Communication extracts the centered 9×9.

A living body stores vitals (type 8) and identity (type 9) together, or it stores neither. A record with only one of those two fails the load. A deer corpse, a hall, meat, and a player or unit corpse omit both. A living deer stores both. The account component is the login account. Kind stays the designation. `family_id` on the identity record is written 0. It is not a family.

Kinds are the macros in `protocol/rulesets/ruleset6.h`: deer corpse 51, meat 11, hall 20, player 30, dead player 31, unit 40, dead unit 41, living deer 50. Action ids are `protocol/queue/queue.h`. The actions this map offers are `afford_regs[]` in `ruleset6.c`.

## Enter, leave, and movement

A destination cell is enterable when it exists, its terrain is not water (1) or mountain (5), and no other positioned entity stands on it. A missing cell or blocked terrain returns `REJECTED`, and the terrain id is the detail for water and mountain. Another body returns `NOT_AFFORDED`. W, A, S, and D step one cell. The movement callback checks that the destination is still in the published map, then runs the same predicate.

ENTER creates the player entity on an enterable cell and stores the account component. A second ENTER for that account leaves the entity where it is. When the positioned-player cap is already full, ENTER returns `FULL` and does not spawn. With flush off, LEAVE destroys that entity and the items it still holds. With flush on, LEAVE keeps the entity, its cell, its inventory, and its account component. The game-master bit is cleared on LEAVE and is not written to the store.

## Harvest, deposit, pickup, and drop

Range is Chebyshev distance at most 1. Harvest requires a positioned deer, quantity above 0, and room in the actor's inventory. It decreases that quantity by one and appends a contained meat item. Quantity 0 destroys the deer. An empty deer returns `EMPTY`. A full pack returns `FULL`.

A harvest command's `target_id` is the corpse. Deposit's command argument `target_id` is the carried item. That field is `proto_action.target_id`. The simulation journal's `target_id` is the body the resource enters, defined in `historian/docs/architecture/schema.md`. `x` and `y` on the deposit command are 0. The hall is the single positioned hall in range. Any other count is not offered, and apply returns `NOT_AFFORDED`. The hall accepts the item when it has a free id slot. Stored quantity is ignored. There is no stacking. The published object `flags` bit 0 is `PROTO_OBJECT_TAKES_ONE`. `project` sets it on a hall whose inventory count is below 8. Eight carried ids leave the bit clear. Deer, meat, units, and players leave `flags` 0. An id that is not in the pack returns `NOT_AFFORDED`. If the hall will not take the item, the id is put back at the index it occupied. `FULL` means that id is back in the pack. `REJECTED` with detail 0 means the put-back did not stick, and the hall quantity stays unchanged. Off-grid movement also returns `REJECTED` with detail 0. `action_id` distinguishes them. Water and mountain still put the terrain id in `detail`.

Pickup and drop use the same range. Pickup takes a positioned item that is not a deer corpse, a hall, or a player or a unit, living or dead (designations 30, 31, 40, and 41), and only when the pack has a free slot. Drop places a carried item on an empty cell and uses that same cargo predicate. The actor's own cell is occupied. Terrain does not decide a drop. Withdraw is opcode 24. Its command argument is an item id held by a hall, a dead player, or a dead unit within Chebyshev 1. The journal columns for that flow are `historian/docs/architecture/schema.md`.

A unit may W, A, S, D, harvest, deposit, withdraw, pickup, and drop. It is not a game master. Birth is the game-master action that creates one. The opcode is still 20. `bump_agent` advances that body's `agent_version` on a change to its position, pack, or vitals. `bump_world` advances `world_version` on a change other observers can see. Neither counter is `generation` or `sim_tick`.

A capability's `world_version` is compared with the counter latched when the tick opened. An earlier harvest or deposit in that tick still bumps the live counter and still applies. It does not stale the rest of the tick. A `world_version` behind the latch is stale. `agent_version` remains that body's live counter.

`move-to` is one cardinal step on the full grid. The search is 4-connected and every enterable step costs one. Water, mountain, and another body stay blocked. Already within Chebyshev 1 returns success and does not move and does not bump a version. No step returns not afforded. Among the steps that remain on a shortest path, the step closest to the straight line from the unit to the target is kept. Equal distance to that line keeps the step on the smaller remaining axis, then north, west, south, east. The worker's own 9×9 search is not this walk. It uses the same tie-break.

## Other actions

`afford_regs[]` also registers kick, destroy, death, scan, create, modify-terrain, pause, unpause, trace-mode, and trace-target. Kick, destroy, death, scan, create, and modify-terrain are offered to a game master. Create places a deer corpse or a hall on an empty enterable cell. Death turns one living body into its corpse and leaves the pack. Destroy removes the body and records each carried item before it. Modify-terrain sets terrain 1 through 5 and leaves occupants. Scan does not change the map. Pause is the switch in `set_persist`, not a store field. While the tick is paused, movement, harvest, deposit, withdraw, pickup, and drop are not afforded. Enter, leave, the trace commands, birth, `claim`, and those game-master edits still apply. Trace commands are offered only while `simulation_trace` is on. They do not change the map or the store.

`PROTO_ACTION_CLAIM` is not in `afford_regs`. Communication posts it when a caste socket registers. The handler writes `owner_account` on every living unit of that caste and leaves every other entity as it is. It does not call `finish_action`, does not bump `world_version`, and does not write the store. A later birth still stamps the new body. Harvest still requires kind 51. A living deer is not a harvest target until death writes that corpse.

`legal_actions` on the hook still takes `const struct proto_map_chunk *`. This body casts that pointer to `struct proto_map6_chunk *`. `cell_count` is not at the same offset in the two headers. Do not read a MAP6 count through `proto_map_chunk`.

## History

The ruleset reports the fact and returns. Rank and the history cutoff live in the simulation. The column roles are `historian/docs/architecture/schema.md`. A harvest writes the flow row and the meat's `entity_created`. A deposit writes the flow row and leaves the meat in the hall inventory. A withdraw writes the reverse flow from a hall or a dead pack. The corpse quantity is `old_value` and `new_value`. `resource_kind` is the flowed designation. Pickup and drop stay inventory rows without that score. A terrain edit that changes the cell writes `command_accepted` with detail `terrain`, the cell, and the old and new terrain ids. Painting the same id again does not. `first_contact` is one row per caste and designation seen, written from `project` the first time a minded unit of that caste has that designation inside its 9×9. The watcher is the primary body (`actor_id`, `entity_id`, `entity_kind`, `caste_id`, and the cell). The body seen is the target (`target_id`, `target_kind`, and `target_actor_id` when that body has a mind). `target_kind` is the key. `resource_kind` is null. A unit that sees itself stores itself as the target. Create of a hall or a carcass does not write one unless such a body is shown it. The seen pairs are forgotten when the process loads a world.

## Persistence

`set_persist` bit 0 is the `flush` key. The simulation calls it once at startup, before load. `0` is off. `1` is on. The value `objects` is not accepted. Flush off reads the store once and does not write. Flush on copies the cells and the entities on the world thread into one STR6 buffer. The simulation flush thread writes that buffer. That thread is `simulation/docs/architecture/simulation-daemon.md`. The affordance block, the cargo block, the result records, and `owner_account` are not in the file. Bits 1 and 2 of the same call are the pause switch. Pause is not written to the store.

Belief maps and the message process are outside this library.

Ruleset 6 is the only store and the floor. The file is one STR6. A later ruleset is another archive and another export.
