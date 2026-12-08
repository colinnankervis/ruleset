# MAP6 (ruleset)

Server-side store. Companion to `protocol/docs/architecture/map6.md`, which owns the frame bytes. The ruleset owns what those bytes mean.

The world is a rectangle. The prepared test map is 200×200, and that is also the load cap: `PROTO_MAP6_SIDE_MAX` is 200 and `PROTO_MAP6_CELL_CAP` is 40000. `load` accepts one STR6 file. A side at or above 200, a cell count that is not width times height, a negative coordinate, a duplicate cell, or a terrain id outside water through mountain fails the load. MAP6 cells carry `x`, `y`, `terrain_id`, `flags`, and a watermark. OBJ6 entities use the component records in `ruleset6.md`. `world_gen` is constant. A cell write stores `sim_tick` in that cell's watermark.

The published image is the whole world. Communication extracts the centered 9×9. The window origin is the world coordinate of local (0,0). The actor is at local (4,4). A carried player or agent is centered on the positioned holder. Cells stay in world coordinates. A still window sends a filtered delta. A move that changes the origin sends a snapshot.

## Persistence

`flush` is the persistence switch:

- `flush=off`, and a missing key, reads the store once at startup and does not write.
- `flush=on` copies the cells and the entities on the world thread. The simulation flush thread writes the authoritative store.

The value `objects` is not accepted. Belief-map files are not this library. Communication owns those. The message process stores no map.

## Still in the records

`family_id` remains on the identity record. It is not a family, and this library does not keep a family store.

## Scaffold

Each `load` and `ruleset6_load_mem` builds one leaf world. The pointer they return is that leaf's published MAP6 image. A second load keeps the first world. `ruleset6_use` binds the calling thread to that image before apply, save, detach, or attach. `SIM_RULESET_VERSION` stays 3. Each present leaf is one STR6, MAP6 cells and OBJ6 entities, side 200, the same load checks as this note. Terrain is water through mountain. Terrain 0 is not stored. There is no elevation.

`root_store_location` names a directory. `scaffold` is the header. `leaf/<index>.str` is that leaf. The header geometry is `protocol/docs/architecture/scaffold.md`. The ruleset does not open the directory. `load` reads one leaf file. `ruleset6_load_mem` reads one buffer the caller keeps. `save` copies one dirty leaf into a buffer. `generate` returns a buffer and does not write a file. The simulation flush thread is the only writer of `leaf/<index>.str`. With flush off, nothing is queued and shutdown writes nothing. A file found at startup is loaded. A missing file stays absent until simulation generates it into the live image.

`ruleset6_detach` lifts the positioned body and every entity reachable from its pack. A drop, deposit, pickup, or withdraw aimed at the neighboring leaf carries that same closure. `ruleset6_attach` and those applies restore the entities into the same packs. A cell is given only where that verb places the root. A repeated id stays with the first parent. A bad id, a blocked cell, or an id collision fails and leaves the destination unchanged. The one-leaf move does not step off the 200 side. Simulation decides a crossing, detaches on the source, and attaches on the destination. A destroy of a body closes every player login in its pack. A unit socket stays.

A destination in another leaf uses the same enterable-cell predicate once that leaf is present. Water, mountain, and another body still refuse the step. Harvest and the other Chebyshev-1 actions whose target sits across the edge are legal only when that predicate passes. Which thread applies the source and which applies the target is `simulation/docs/architecture/simulation-daemon.md`.

`generate` is on the ruleset export. It does not touch a live world. The inputs are the scaffold seed, the leaf index, a 10×10 coarse paint, and four borders of ten block types. A NULL paint is the noise fill, and a noise call rejects a border. A paint cell of 0 means unpainted. It is not a stored terrain. A NULL border means that side has no outside cells. The function returns one STR6. The same seed and the same inputs return the same bytes. The caller copies each border.

The coarse grid divides the 200 side into cells of 20. An unpainted cell becomes water, plains, or forest from a hash of the seed and the coarse coordinate. The interior of a painted cell keeps that terrain. Forest grows a few plains clearings. Plains grows a few forest clumps. A clump does not cross a coarse edge painted as another type. Water against land writes a coast band of one or two cells inside the water. The neighboring land keeps its terrain up to the shared edge. Movement is cardinal, so the corner cells where two water blocks meet are coast and the step can pass. Mountain does not touch water. The mountain inset leaves plains on the land side of that shore. One majority pass then replaces a cell whose four neighbors are a different terrain. Each border byte is the block type just outside that side. The generator expands it across the twenty outside cells and uses it as a land/water test for the coast band and the shore repair. It does not write those cells into the leaf. Coast is not land for the repair, so the band does not grow a third cell. A corner outside both axes is absent. The diagonal leaf is not an input. y=0 is south. The north border is the neighbor's coarse row 0, the south border is the neighbor's coarse row 9, the east border is the neighbor's coarse column 0, and the west border is the neighbor's coarse column 9. Index 0 of a north or south border is the west end. Index 0 of an east or west border is the south end. The same seed, leaf index, preview, and four borders return the same STR6 in either order. A later dig does not enter the next call.

A file found at startup is that leaf from then on. `generate` is not called again for that index. A leaf that was only generated in memory is generated again on the next start. `map_creator` is the offline caller. Simulation is the runtime caller. Simulation does not link `map_creator`.

## Out of scope

Message-host, team tables, desire and intent routing, designation-based expiry of remembered objects, columnar branch records, and voxel leaves.
