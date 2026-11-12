## Project instructions

- Server rulesets. Plain C. Static libraries linked into simulation and communication. Client presentation and agent readout are other repositories.
- `ruleset6/` is the live ruleset. `ruleset6.c` is the policy. `ecs.h` is private to that directory and is included only by `ruleset6.c`. The export is `sim_ruleset6_export`, declared in `protocol/rulesets/ruleset6.h`. The archive is `build/libruleset6.a`. Its compile line uses `-Iruleset6` so this `ecs.h` is the one that is included.
- `ruleset5/` is deprecated. It still builds `libruleset5.a`, `map_creator`, and `map5_5_to_map5_6`. Do not add behavior there. `ruleset6` does not include a ruleset5 header. Do not delete this directory unless asked.
- `include/sim_event.h` is the shared log record. A geometric type that stays on the world thread belongs in `include/`. A field that crosses a process belongs in protocol.
- The hook table is `protocol/rulesets/ruleset_contract.h`. This repository implements `load`, `apply`, `legal_actions`, and `save`. It does not redefine that struct.
- Kinds are the macros in `protocol/rulesets/ruleset6.h`. Action ids are `protocol/queue/queue.h`. This repository does not define a second set of numbers. The actions this map offers are `afford_regs[]` in `ruleset6/ruleset6.c`. A new action is a row there. The collectors stay in the `.c` file.
- `docs/architecture/ruleset6.md` and `docs/architecture/map6.md` bind load, save, and the viewport. `docs/architecture/perception.md` names client presentation and agent readout. Those caches are not this library. Belief maps and the message process are outside this library. The ruleset supplies the authoritative world.
- `build/` is compiler output. `make test` builds and runs `ruleset6/ruleset6_test.c` and `ruleset5/ruleset5_test.c`.

## Branch rules

- Work on `code`. That branch is the source of truth for the programs and the notes. Update markdown there.
- `docs` is the branch the Grok.com web UI pushes. A session may add markdown under `docs/architecture` there. `merge-to-main.sh docs` merges that branch into `main`. `merge-to-main.sh code` merges `code` into `main`. Then `sync-lanes.sh` brings `main` back into `code` and `docs`.


## Architecture notes

Each decision has one owner. Another repository keeps a note only when that process does something the owner does not already say.

| Decision | Owner |
|---|---|
| Frame layouts, action ids, result codes | protocol |
| Movement, harvest, affordances, the store, the entity set | ruleset |
| Tick, queue, save thread, which export runs | simulation |
| What is extracted and sent on a session | communication |
| Drawing and keys | client |
| Readout and the script worker | agent |
| Tables and grants | historian |
| Process spawn and game.conf | master |
| Shared maps and desires, once those exist | message |

This repository owns ruleset. Do not restate another owner's decision. Do not move or delete architecture notes unless this session was asked to sort documents. An unbuilt phase stays.
