# MAP6 (ruleset)

Server-side ruleset contract. Companion to protocol docs/architecture/map6.md.
Rulesets are static libraries linked into simulation and communication.
Client and agent presentation/readout are separate.

## World and snapshots

- World is 100×100.
- Ruleset6 publishes a centered 9×9 (entity at local 4,4).
- Snapshots carry:
  - origin/offset (world coordinates of local 0,0)
  - publisher tag
  - geometry id
  - per-cell generation watermark
- Multi-chunk replies keep PROTO_VIEW_MORE set until the final frame.

## Belief maps

Not owned by the ruleset. Communication writes per-observer belief maps; the message process (later) writes team belief maps. The ruleset only supplies the authoritative world state that those belief maps sample.

## Persistence

flush is the persistence switch (name unchanged):

- flush=off: simulation store is read once at startup and never written. No flush threads.
- flush=on: simulation flush thread writes the authoritative store. Belief-map flushes are communication/message responsibility.

## Isolation

Ruleset5 path is untouched. All window extraction, new header fields, and 100×100 assumptions live only in the ruleset6 implementation. ruleset5 still stores `family_id` on the object record and writes it 0. STR, MAP, and OBJ family fields stay until the MAP6 pass. Do not strip them in a ruleset5 edit.

## Out of scope

Message-host, team tables, desire/intent routing, designation-based expiry of remembered objects, map hierarchy.
