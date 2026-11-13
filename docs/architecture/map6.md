# MAP6 (ruleset)

Server-side store. Companion to `protocol/docs/architecture/map6.md`, which owns the frame bytes. The ruleset owns what those bytes mean.

The world is a rectangle. The prepared test map is 200×200, and that is also the load cap: `PROTO_MAP6_SIDE_MAX` is 200 and `PROTO_MAP6_CELL_CAP` is 40000. `load` accepts one STR6 file. A side at or above 200, a cell count that is not width times height, a negative coordinate, a duplicate cell, or a terrain id outside water through mountain fails the load. MAP6 cells carry `x`, `y`, `terrain_id`, `flags`, and a watermark. OBJ6 entities use the component records in `ruleset6.md`. `world_gen` is constant. A cell write stores `sim_tick` in that cell's watermark.

The published image is the whole world. Communication extracts the centered 9×9. The window origin is the world coordinate of local (0,0). The actor is at local (4,4). Cells stay in world coordinates. A still window sends a filtered delta. A move that changes the origin sends a snapshot.

## Persistence

`flush` is the persistence switch:

- `flush=off`, and a missing key, reads the store once at startup and does not write.
- `flush=on` copies the cells and the entities on the world thread. The simulation flush thread writes the authoritative store.

The value `objects` is not accepted. Belief-map files are not this library. Communication owns those. The message process stores no map.

## Still in the records

`family_id` remains on the identity record. Ruleset 5 writes it 0. It is not a family, and this library does not keep a family store. Do not strip the field in a Ruleset 5 edit. Do not add behavior to `ruleset5/`.

## Out of scope

Message-host, team tables, desire and intent routing, designation-based expiry of remembered objects, and map hierarchy.
