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

## Scaffold (unbuilt)

The built world stays one rectangle and one STR6 file. The scaffold phase keeps Ruleset 6 as the leaf. Each present leaf is one STR6, MAP6 cells and OBJ6 entities, side 200, the same load checks as this note. Terrain is water through mountain. Terrain 0 is not stored. There is no elevation.

`root_store_location` names a directory. `scaffold` is the header. `leaf/<index>.str` is that leaf. The header geometry is `protocol/docs/architecture/scaffold.md`. `load` reads one leaf file into that leaf. A missing file leaves the leaf absent. `save` copies one dirty leaf. The simulation flush thread writes that buffer. A crossing renames the source file first and the destination file second. A crash between those renames drops the actor who was in flight and does not leave two copies. The cell watermark is that leaf's tick.

A destination in another leaf uses the same enterable-cell predicate once that leaf is present. Water, mountain, and another body still refuse the step. Harvest and the other Chebyshev-1 actions whose target sits across the edge are legal only when that predicate passes. Which thread applies the source and which applies the target is `simulation/docs/architecture/simulation-daemon.md`.

`generate` is on the ruleset export. It does not touch the live world. The inputs are the scaffold seed, the leaf index, a 10×10 coarse paint, and the published edges of neighbors that are already present. A NULL paint is the noise fill. A paint cell of 0 means unpainted. It is not a stored terrain. The function returns one STR6. The same seed and the same inputs return the same bytes. Loading a scaffold directory is not built. This call only builds the bytes.

The coarse grid divides the 200 side into cells of 20. An unpainted cell becomes water, plains, or forest from a hash of the seed and the coarse coordinate. The interior of a painted cell keeps that terrain. Forest grows a few plains clearings. Plains grows a few forest clumps. A clump does not cross a coarse edge painted as another type. Water against land writes a coast band of one or two cells inside the water. The neighboring land keeps its terrain up to the shared edge. Movement is cardinal, so the corner cells where two water blocks meet are coast and the step can pass. Mountain does not touch water. The mountain inset leaves plains on the land side of that shore. One majority pass then replaces a cell whose four neighbors are a different terrain. An authored neighbor edge replaces the generated cells on that edge. An absent neighbor does not. The shared edge of two absent leaves is a function of the seed and the two indexes, so the border does not depend on which leaf was generated first.

A file on disk is the leaf from then on. `generate` is not called again for that index. `map_creator` is the offline caller. Simulation is the runtime caller. Simulation does not link `map_creator`.

## Out of scope

Message-host, team tables, desire and intent routing, designation-based expiry of remembered objects, columnar branch records, and voxel leaves.
