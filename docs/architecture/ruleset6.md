# Ruleset 6

Server-side ruleset. Static library exporting sim_ruleset6_export.
Layout follows ruleset5/ exactly.

All Ruleset 5 actions, predicates, components, affordance/cargo/result layouts, and per-actor_id view slicing are carried forward.
STR6 (MAP6 + OBJ6) replaces STR5.
world_gen is constant; per-cell watermark is sim_tick written on every cell modification.

Phase 1 publishes the centered 9×9 viewport (actor at local 4,4) with origin/offset, publisher tag, world_gen, and watermarks.
Belief maps and the message process are outside this library.

flush semantics are identical to Ruleset 5.
