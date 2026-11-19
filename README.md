# ruleset

Server rulesets. Plain C. `ruleset6/` exports `sim_ruleset6_export`. `include/sim_event.h` is the shared log record. A later ruleset is another directory and another export.

Lanes:

- `main` is the integration branch.
- `code` is the working branch and the source of truth.
- `docs` is the branch the Grok.com web UI pushes. A session may add markdown under `docs/architecture` there. `merge-to-main.sh docs` merges that branch into `main`. `merge-to-main.sh code` merges `code` into `main`. Then `sync-lanes.sh` brings `main` back into `code` and `docs`.
