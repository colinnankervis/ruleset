/* Load the prepared STR6, check the 9 by 9, and stamp a watermark. */
#include "rulesets/ruleset6.h"
#include "sim_event.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int ruleset6_test_set_terrain(int32_t x, int32_t y, uint32_t terrain);
int ruleset6_test_owner(uint64_t object_id, uint64_t *out);
int ruleset6_test_result_n(uint32_t *out);
int ruleset6_test_world(uint64_t *out);
int ruleset6_test_stock(uint64_t object_id, int count);
int ruleset6_test_unit(int32_t x, int32_t y, uint32_t caste, uint64_t *out_id);
int ruleset6_test_place(uint32_t kind, const char *name, uint16_t name_len, int32_t x, int32_t y,
			int32_t qty, int32_t cap, uint64_t *out_id);
int ruleset6_test_toward(uint64_t self_id, int32_t tx, int32_t ty, uint16_t *action);
int ruleset6_test_shift(uint64_t self_id, uint16_t action);
int ruleset6_test_at(uint64_t self_id, int32_t *x, int32_t *y);
int ruleset6_test_clock(uint64_t *tick, uint64_t *world);
int ruleset6_test_agent_version(uint64_t object_id, uint64_t *out);
int ruleset6_test_qty(uint64_t object_id, int32_t *out);
int ruleset6_test_capability(void *image, uint64_t actor, const char *text, uint16_t *code,
			     uint32_t *flag);
int ruleset6_test_gm(int32_t x, int32_t y, uint64_t account);
int ruleset6_test_give(uint64_t account, uint32_t kind, const char *name, uint16_t name_len,
		       int32_t qty, uint64_t *out_id);
int ruleset6_test_body(uint64_t object_id, uint32_t *kind, uint64_t *actor, uint32_t *caste,
		       uint32_t *inv_n, int32_t *qty, int *minded);
int ruleset6_test_afford_has(uint64_t actor, uint16_t action, uint64_t entity);
int ruleset6_test_afford_n(uint64_t actor, uint32_t *out);
int ruleset6_test_events_clear(void);
int ruleset6_test_event_n(uint32_t *out);
int ruleset6_test_event(uint32_t index, struct sim_event *out);
int ruleset6_test_last_result(uint16_t *code, uint64_t *target);

static int fails;

static void expect(int cond, const char *what)
{
	if (cond)
		return;
	fprintf(stderr, "fail: %s\n", what);
	fails++;
}

static void paint(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t terrain)
{
	int32_t x;
	int32_t y;

	for (y = y0; y <= y1; y++) {
		for (x = x0; x <= x1; x++)
			expect(ruleset6_test_set_terrain(x, y, terrain) == 0, "paint");
	}
}

/* Column x = 12 is water through y = 12, so the south side of the
 * wall is closed. The shortest slope is then the eight-step north
 * detour. Three water cells alone would leave y = 9 open.
 */
static void walk_steps(uint64_t self, int32_t tx, int32_t ty, const uint16_t *steps, int n,
		       int32_t end_x, int32_t end_y, int32_t forbid_x, int32_t forbid_y)
{
	int i;

	for (i = 0; i < n; i++) {
		uint16_t action = 0;
		int32_t x = -1;
		int32_t y = -1;
		char what[64];

		snprintf(what, sizeof what, "toward %d", i);
		expect(ruleset6_test_toward(self, tx, ty, &action) == 0, what);
		snprintf(what, sizeof what, "step %d got %u", i, action);
		expect(action == steps[i], what);
		expect(ruleset6_test_shift(self, action) == 0, "shift");
		expect(ruleset6_test_at(self, &x, &y) == 0, "at");
		expect(!(x == forbid_x && y == forbid_y), "entered wall");
		expect(!(x == tx && y == ty), "stepped on target");
	}
	{
		int32_t x = -1;
		int32_t y = -1;
		uint16_t action = 99;

		expect(ruleset6_test_at(self, &x, &y) == 0, "end at");
		expect(x == end_x && y == end_y, "end cell");
		expect(ruleset6_test_toward(self, tx, ty, &action) == 1, "arrived");
		expect(ruleset6_test_at(self, &x, &y) == 0 && x == end_x && y == end_y, "stayed");
	}
}

static void test_slope(void)
{
	uint64_t unit = 0;
	uint64_t deer = 0;
	uint64_t boxed = 0;
	uint64_t far = 0;
	uint64_t beside = 0;
	uint64_t neighbor = 0;
	uint16_t action = 0;
	int32_t y;
	static const uint16_t slope[] = {
		(uint16_t)PROTO_ACTION_D, (uint16_t)PROTO_ACTION_D, (uint16_t)PROTO_ACTION_W,
		(uint16_t)PROTO_ACTION_D, (uint16_t)PROTO_ACTION_W, (uint16_t)PROTO_ACTION_D
	};
	static const uint16_t detour[] = {
		(uint16_t)PROTO_ACTION_D, (uint16_t)PROTO_ACTION_W, (uint16_t)PROTO_ACTION_W,
		(uint16_t)PROTO_ACTION_W, (uint16_t)PROTO_ACTION_D, (uint16_t)PROTO_ACTION_D,
		(uint16_t)PROTO_ACTION_S, (uint16_t)PROTO_ACTION_S
	};

	paint(18, 18, 28, 26, PROTO_TERRAIN_PLAINS);
	expect(ruleset6_test_place(RULESET6_KIND_UNIT, NULL, 0, 20, 20, 0, 0, &unit) == 0,
	       "place slope unit");
	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 25, 23, 1, 1, &deer) == 0,
	       "place slope deer");
	walk_steps(unit, 25, 23, slope, 6, 24, 22, -1, -1);

	paint(8, 8, 16, 15, PROTO_TERRAIN_PLAINS);
	for (y = 0; y <= 12; y++)
		expect(ruleset6_test_set_terrain(12, y, PROTO_TERRAIN_WATER) == 0, "wall");
	expect(ruleset6_test_place(RULESET6_KIND_UNIT, NULL, 0, 10, 10, 0, 0, &unit) == 0,
	       "place detour unit");
	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 14, 10, 1, 1, &deer) == 0,
	       "place detour deer");
	walk_steps(unit, 14, 10, detour, 8, 13, 11, 12, 10);

	expect(ruleset6_test_set_terrain(30, 30, PROTO_TERRAIN_PLAINS) == 0, "cage floor");
	expect(ruleset6_test_set_terrain(30, 31, PROTO_TERRAIN_WATER) == 0, "cage n");
	expect(ruleset6_test_set_terrain(29, 30, PROTO_TERRAIN_WATER) == 0, "cage w");
	expect(ruleset6_test_set_terrain(30, 29, PROTO_TERRAIN_WATER) == 0, "cage s");
	expect(ruleset6_test_set_terrain(31, 30, PROTO_TERRAIN_WATER) == 0, "cage e");
	expect(ruleset6_test_place(RULESET6_KIND_UNIT, NULL, 0, 30, 30, 0, 0, &boxed) == 0,
	       "place boxed");
	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 34, 34, 1, 1, &far) == 0,
	       "place far");
	expect(ruleset6_test_toward(boxed, 34, 34, &action) == 2, "no route");

	expect(ruleset6_test_place(RULESET6_KIND_UNIT, NULL, 0, 40, 40, 0, 0, &beside) == 0,
	       "place beside");
	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 41, 40, 1, 1, &neighbor) == 0,
	       "place neighbor");
	expect(ruleset6_test_toward(beside, 41, 40, &action) == 1, "already beside");
}

static const struct proto_map_object *map6_object(const struct proto_map6_chunk *chunk,
						 uint64_t object_id)
{
	const struct proto_map6_cell *cells;
	const struct proto_map_object *objects;
	uint32_t i;

	if (chunk == NULL)
		return NULL;
	cells = (const struct proto_map6_cell *)(chunk + 1);
	objects = (const struct proto_map_object *)(cells + chunk->cell_count);
	for (i = 0; i < chunk->object_count && i < PROTO_MAP6_OBJECT_CAP; i++) {
		if (objects[i].object_id == object_id)
			return &objects[i];
	}
	return NULL;
}

static const struct proto_map6_tail *map6_tail(const struct proto_map6_chunk *chunk)
{
	const unsigned char *base = (const unsigned char *)chunk;
	size_t off;

	off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
	      (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map_object);
	return (const struct proto_map6_tail *)(base + off);
}

static void post_claim(const struct sim_ruleset *rs, void *image, uint32_t caste,
		       uint32_t account)
{
	struct proto_action slot;

	memset(&slot, 0, sizeof slot);
	slot.actor_id = account;
	slot.action_id = (uint16_t)PROTO_ACTION_CLAIM;
	slot.target_id = caste;
	slot.reserved1 = account;
	rs->apply(image, &slot);
}

/* A hall with a free id slot publishes the bit, including one whose
 * quantity already fills its capacity. Eight items and a deer do not.
 * Claim restamps that caste and publishes nothing.
 */
static void test_room(const struct sim_ruleset *rs, void *image)
{
	struct proto_map6_chunk *chunk = image;
	struct proto_action tick;
	const struct proto_map_object *obj;
	uint64_t open_id = 0;
	uint64_t full_id = 0;
	uint64_t packed_id = 0;
	uint64_t deer_id = 0;
	uint64_t mine = 0;
	uint64_t other = 0;
	uint64_t owner = 0;
	uint64_t world = 0;
	uint64_t world_after = 0;
	uint32_t results = 1;
	uint32_t account = (uint32_t)(PROTO_AGENT_ACTOR_BASE + 1ull);
	uint32_t account2 = (uint32_t)(PROTO_AGENT_ACTOR_BASE + 2ull);

	expect(ruleset6_test_place(RULESET6_KIND_HALL, NULL, 0, 50, 50, 0, 100, &open_id) == 0,
	       "place open hall");
	expect(ruleset6_test_place(RULESET6_KIND_HALL, NULL, 0, 52, 50, 4, 4, &full_id) == 0,
	       "place full hall");
	expect(ruleset6_test_place(RULESET6_KIND_HALL, NULL, 0, 54, 50, 0, 100, &packed_id) == 0,
	       "place packed hall");
	expect(ruleset6_test_stock(packed_id, 8) == 0, "stock eight");
	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 56, 50, 1, 1, &deer_id) == 0,
	       "place room deer");
	expect(ruleset6_test_unit(58, 50, 3, &mine) == 0, "place caste unit");
	expect(ruleset6_test_unit(60, 50, 4, &other) == 0, "place other caste");

	memset(&tick, 0, sizeof tick);
	rs->apply(image, &tick);
	chunk = image;
	obj = map6_object(chunk, open_id);
	expect(obj != NULL && obj->flags == (uint32_t)PROTO_OBJECT_TAKES_ONE, "open hall bit");
	obj = map6_object(chunk, full_id);
	expect(obj != NULL && obj->flags == (uint32_t)PROTO_OBJECT_TAKES_ONE,
	       "full quantity still has a slot");
	obj = map6_object(chunk, packed_id);
	expect(obj != NULL && obj->flags == 0, "packed hall bit");
	obj = map6_object(chunk, deer_id);
	expect(obj != NULL && obj->flags == 0, "deer flags");
	obj = map6_object(chunk, mine);
	expect(obj != NULL && obj->flags == 0, "unit flags");

	expect(ruleset6_test_world(&world) == 0, "world before");
	expect(ruleset6_test_result_n(&results) == 0 && results == 0, "no result before claim");
	post_claim(rs, image, 3, account);
	expect(ruleset6_test_owner(mine, &owner) == 0 && owner == account, "caste owner");
	expect(ruleset6_test_owner(other, &owner) == 0 && owner == 0, "other caste");
	expect(ruleset6_test_owner(deer_id, &owner) == 0 && owner == 0, "deer owner");
	expect(ruleset6_test_owner(open_id, &owner) == 0 && owner == 0, "hall owner");
	expect(ruleset6_test_result_n(&results) == 0 && results == 0, "claim adds no result");
	expect(ruleset6_test_world(&world_after) == 0 && world_after == world, "claim holds world");
	post_claim(rs, image, 3, account2);
	expect(ruleset6_test_owner(mine, &owner) == 0 && owner == account2, "owner restamp");
	expect(ruleset6_test_owner(other, &owner) == 0 && owner == 0, "other caste holds");
	expect(ruleset6_test_result_n(&results) == 0 && results == 0, "restamp adds no result");
	expect(ruleset6_test_world(&world_after) == 0 && world_after == world, "restamp holds world");
	rs->apply(image, &tick);
	chunk = image;
	expect(map6_tail(chunk)->result_count == 0, "claim publishes nothing");
}

static int cap_text(char *dst, size_t cap, uint64_t tick, uint64_t world, uint64_t agent,
		    uint64_t actor, const char *afford, uint64_t target, const char *token)
{
	int n;

	n = snprintf(dst, cap,
		     "(:capability-request :schema-version 1 :sim-tick %llu :seq 1 "
		     ":agent-id %llu :world-version %llu :agent-version %llu :expiry %llu "
		     ":affordance-id %s :arguments (:target %llu) :preconditions () "
		     ":constraints () :resume-token \"%s\" :sketch-id \"sketch\" "
		     ":cursor \"cursor\")",
		     (unsigned long long)tick, (unsigned long long)actor,
		     (unsigned long long)world, (unsigned long long)agent,
		     (unsigned long long)(tick + 8u), afford, (unsigned long long)target, token);
	if (n < 0 || (size_t)n >= cap)
		return -1;
	return n;
}

/* A harvest bumps the live world counter. A move stamped with the
 * version latched at tick open still steps. A packet behind that
 * body's agent counter stays put. After the tick closes, a packet
 * behind the new latch stays put and a current one steps.
 */
static void test_same_tick(const struct sim_ruleset *rs, void *image)
{
	struct proto_action tick;
	char text[512];
	uint64_t deer = 0;
	uint64_t mark = 0;
	uint64_t harvester = 0;
	uint64_t walker = 0;
	uint64_t world = 0;
	uint64_t opened = 0;
	uint64_t tick_now = 0;
	uint64_t agent = 0;
	uint64_t walker_actor;
	uint64_t harvest_actor;
	int32_t qty = 0;
	int32_t hx = 0;
	int32_t hy = 0;
	int32_t wx = 0;
	int32_t wy = 0;
	int32_t sx = 0;
	int32_t sy = 0;
	uint16_t code = 0;
	uint32_t flag = 0;

	paint(80, 80, 90, 84, PROTO_TERRAIN_PLAINS);
	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 81, 80, 5, 5, &deer) == 0,
	       "place harvest deer");
	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 84, 82, 1, 1, &mark) == 0,
	       "place move mark");
	expect(ruleset6_test_unit(80, 80, 7, &harvester) == 0, "place harvester");
	expect(ruleset6_test_unit(80, 82, 7, &walker) == 0, "place walker");
	harvest_actor = PROTO_UNIT_ACTOR_BASE + harvester;
	walker_actor = PROTO_UNIT_ACTOR_BASE + walker;

	memset(&tick, 0, sizeof tick);
	rs->apply(image, &tick);
	expect(ruleset6_test_clock(&tick_now, &world) == 0, "clock at open");
	expect(ruleset6_test_qty(deer, &qty) == 0 && qty == 5, "deer stock before");
	expect(ruleset6_test_at(harvester, &hx, &hy) == 0 && hx == 80 && hy == 80, "harvester cell");
	expect(ruleset6_test_at(walker, &wx, &wy) == 0 && wx == 80 && wy == 82, "walker cell");
	expect(ruleset6_test_agent_version(walker, &agent) == 0, "walker agent before");

	expect(cap_text(text, sizeof text, tick_now, world, 0, harvest_actor, "harvest", deer,
			"harvest-token") > 0,
	       "harvest text");
	expect(ruleset6_test_capability(image, harvest_actor, text, &code, &flag) == 0,
	       "harvest result");
	expect(code == (uint16_t)PROTO_RESULT_OK && flag == 0u, "harvest ok");
	expect(ruleset6_test_qty(deer, &qty) == 0 && qty == 4, "deer stock changed");
	expect(ruleset6_test_clock(&tick_now, &opened) == 0 && opened > world, "harvest bumped world");
	expect(ruleset6_test_at(harvester, &hx, &hy) == 0 && hx == 80 && hy == 80, "harvester stayed");

	expect(cap_text(text, sizeof text, tick_now, world, agent, walker_actor, "move-to", mark,
			"move-token") > 0,
	       "move text");
	expect(ruleset6_test_capability(image, walker_actor, text, &code, &flag) == 0, "move result");
	expect(code == (uint16_t)PROTO_RESULT_OK && flag == 0u, "move ok");
	expect(ruleset6_test_at(walker, &sx, &sy) == 0 && sx == wx + 1 && sy == wy, "walker stepped");

	expect(cap_text(text, sizeof text, tick_now, world, agent, walker_actor, "move-to", mark,
			"agent-stale") > 0,
	       "agent stale text");
	expect(ruleset6_test_capability(image, walker_actor, text, &code, &flag) == 0,
	       "agent stale result");
	expect(code == (uint16_t)PROTO_VIEW_REJECT_STALE && flag == 1u, "agent behind is stale");
	expect(ruleset6_test_at(walker, &sx, &sy) == 0 && sx == wx + 1 && sy == wy,
	       "agent stale stayed");

	rs->apply(image, &tick);
	expect(ruleset6_test_clock(&tick_now, &opened) == 0 && opened > world, "tick opened ahead");
	expect(ruleset6_test_agent_version(walker, &agent) == 0 && agent > 0, "walker agent after step");
	wx = sx;
	wy = sy;

	expect(cap_text(text, sizeof text, tick_now, world, agent, walker_actor, "move-to", mark,
			"world-stale") > 0,
	       "world stale text");
	expect(ruleset6_test_capability(image, walker_actor, text, &code, &flag) == 0,
	       "world stale result");
	expect(code == (uint16_t)PROTO_VIEW_REJECT_STALE && flag == 1u, "world behind is stale");
	expect(ruleset6_test_at(walker, &sx, &sy) == 0 && sx == wx && sy == wy, "world stale stayed");

	expect(cap_text(text, sizeof text, tick_now, opened, agent, walker_actor, "move-to", mark,
			"move-again") > 0,
	       "current text");
	expect(ruleset6_test_capability(image, walker_actor, text, &code, &flag) == 0,
	       "current result");
	expect(code == (uint16_t)PROTO_RESULT_OK && flag == 0u, "current ok");
	expect(ruleset6_test_at(walker, &sx, &sy) == 0 && sx == wx + 1 && sy == wy, "walker stepped again");
}

static const struct proto_map_object *designation_at(const struct proto_map6_chunk *chunk,
						    int32_t x, int32_t y, uint32_t designation)
{
	const struct proto_map6_cell *cells;
	const struct proto_map_object *objects;
	uint32_t i;

	if (chunk == NULL)
		return NULL;
	cells = (const struct proto_map6_cell *)(chunk + 1);
	objects = (const struct proto_map_object *)(cells + chunk->cell_count);
	for (i = 0; i < chunk->object_count && i < PROTO_MAP6_OBJECT_CAP; i++) {
		if (objects[i].x == x && objects[i].y == y &&
		    objects[i].designation_id == designation)
			return &objects[i];
	}
	return NULL;
}

static int count_kind(uint16_t kind)
{
	uint32_t n = 0;
	uint32_t i;
	int found = 0;

	if (ruleset6_test_event_n(&n) != 0)
		return -1;
	for (i = 0; i < n; i++) {
		struct sim_event ev;

		if (ruleset6_test_event(i, &ev) != 0)
			continue;
		if (ev.kind == kind)
			found++;
	}
	return found;
}

static int take_kind(uint16_t kind, int which, struct sim_event *out)
{
	uint32_t n = 0;
	uint32_t i;
	int seen = 0;

	if (out == NULL || ruleset6_test_event_n(&n) != 0)
		return -1;
	for (i = 0; i < n; i++) {
		struct sim_event ev;

		if (ruleset6_test_event(i, &ev) != 0)
			continue;
		if (ev.kind != kind)
			continue;
		if (seen == which) {
			*out = ev;
			return 0;
		}
		seen++;
	}
	return -1;
}

static void put_designation(struct proto_action *slot, const char *prefix, uint16_t kind)
{
	size_t n = 0;

	if (prefix != NULL) {
		n = strlen(prefix);
		memcpy(slot->resume_token, prefix, n);
	}
	slot->resume_token[n] = (uint8_t)(kind & 0xffu);
	slot->resume_token[n + 1u] = (uint8_t)((kind >> 8) & 0xffu);
	slot->token_len = (uint16_t)(n + 2u);
}

static void post_birth(const struct sim_ruleset *rs, void *image, uint64_t gm, uint64_t owner,
		       uint64_t caste, uint16_t kind, int32_t x, int32_t y, const char *prefix)
{
	struct proto_action slot;

	memset(&slot, 0, sizeof slot);
	slot.actor_id = gm;
	slot.action_id = (uint16_t)PROTO_ACTION_SPAWNUNIT;
	slot.target_id = caste;
	slot.reserved1 = owner;
	slot.x = x;
	slot.y = y;
	put_designation(&slot, prefix, kind);
	rs->apply(image, &slot);
}

static void post_cell(const struct sim_ruleset *rs, void *image, uint64_t gm, uint16_t action,
		     int32_t x, int32_t y)
{
	struct proto_action slot;

	memset(&slot, 0, sizeof slot);
	slot.actor_id = gm;
	slot.action_id = action;
	slot.x = x;
	slot.y = y;
	rs->apply(image, &slot);
}

/* Birth binds a mind and writes no quantity. Death keeps the object
 * id, writes the corpse, and logs the mind before the clear. A packed
 * corpse destroyed by the game master records each item first.
 */
static void test_lives(const struct sim_ruleset *rs, void *image)
{
	const struct proto_map6_chunk *chunk = image;
	const struct proto_map_object *obj;
	struct sim_event ev;
	struct sim_event item;
	struct sim_event body;
	uint64_t gm = 42;
	uint64_t owner = PROTO_AGENT_ACTOR_BASE + 9ull;
	uint64_t deer = 0;
	uint64_t unit = 0;
	uint64_t hall = 0;
	uint64_t mind = 0;
	uint32_t kind = 0;
	uint32_t caste = 0;
	uint32_t inv_n = 0;
	uint64_t actor = 0;
	int32_t qty = 0;
	int minded = 0;
	uint16_t code = 0;
	uint64_t target = 1;

	paint(100, 100, 100, 108, PROTO_TERRAIN_PLAINS);
	expect(ruleset6_test_gm(100, 102, gm) == 0, "plant gm");

	expect(ruleset6_test_events_clear() == 0, "clear bad birth");
	post_birth(rs, image, gm, owner, 11, (uint16_t)RULESET6_KIND_DEER, 100, 100, NULL);
	expect(ruleset6_test_last_result(&code, &target) == 0, "bad birth result");
	expect(code == (uint16_t)PROTO_RESULT_NOT_AFFORDED, "carcass birth refused");
	expect(count_kind((uint16_t)SIM_EVENT_BIRTH) == 0, "carcass birth logs nothing");

	expect(ruleset6_test_events_clear() == 0, "clear deer birth");
	post_birth(rs, image, gm, owner, 11, (uint16_t)RULESET6_KIND_DEER_LIVE, 100, 100,
		   "player:1");
	expect(ruleset6_test_last_result(&code, &target) == 0, "deer birth result");
	expect(code == (uint16_t)PROTO_RESULT_OK && target == 11u, "deer birth ok");
	chunk = image;
	obj = designation_at(chunk, 100, 100, RULESET6_KIND_DEER_LIVE);
	expect(obj != NULL, "live deer published");
	if (obj == NULL)
		return;
	deer = obj->object_id;
	mind = PROTO_UNIT_ACTOR_BASE + deer;
	expect(obj->actor_id == mind && obj->caste_id == 11u, "live deer mind");
	expect(ruleset6_test_body(deer, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0,
	       "read live deer");
	expect(kind == RULESET6_KIND_DEER_LIVE && actor == mind && caste == 11u && inv_n == 0 &&
		       qty == INT32_MIN && minded == 1,
	       "live deer has no quantity");
	expect(count_kind((uint16_t)SIM_EVENT_BIRTH) == 1, "one birth");
	expect(count_kind((uint16_t)SIM_EVENT_ENTITY_CREATED) == 0, "birth is not a create");
	expect(take_kind((uint16_t)SIM_EVENT_BIRTH, 0, &ev) == 0, "birth row");
	expect(ev.have_actor && ev.actor_id == mind && ev.actor_id != gm, "birth actor is the mind");
	expect(ev.have_entity && ev.entity_id == deer, "birth entity");
	expect(ev.have_caste && ev.caste_id == 11u, "birth caste");
	expect(ev.have_entity_kind && ev.entity_kind == RULESET6_KIND_DEER_LIVE, "birth kind");
	expect(ev.have_xy && ev.x == 100 && ev.y == 100, "birth cell");
	expect(!ev.have_amount && !ev.have_target_actor, "birth has no amount");
	expect(ev.have_source && strcmp(ev.source, "gm") == 0, "birth source");
	expect(ev.have_detail && strcmp(ev.detail, "birth") == 0, "birth detail");

	expect(ruleset6_test_events_clear() == 0, "clear deer death");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DEATH, 100, 100);
	expect(ruleset6_test_last_result(&code, &target) == 0, "deer death result");
	expect(code == (uint16_t)PROTO_RESULT_OK && target == 0, "deer death ok");
	expect(ruleset6_test_body(deer, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0,
	       "read deer corpse");
	expect(kind == RULESET6_KIND_DEER && actor == 0 && caste == 0 && inv_n == 0 && qty == 5 &&
		       minded == 0,
	       "deer corpse keeps the id");
	chunk = image;
	obj = map6_object(chunk, deer);
	expect(obj != NULL && obj->actor_id == 0 && obj->caste_id == 0 &&
		       obj->designation_id == RULESET6_KIND_DEER,
	       "corpse published without a mind");
	expect(count_kind((uint16_t)SIM_EVENT_DEATH) == 1, "one death");
	expect(take_kind((uint16_t)SIM_EVENT_DEATH, 0, &ev) == 0, "death row");
	expect(ev.have_actor && ev.actor_id == gm, "death names the gm");
	expect(ev.have_entity && ev.entity_id == PROTO_PLAYER_OBJECT_BASE + gm,
	       "death entity is the gm body");
	expect(!ev.have_caste, "death caste is the writer's");
	expect(ev.have_entity_kind && ev.entity_kind == RULESET6_KIND_PLAYER, "death writer kind");
	expect(ev.have_target && ev.target_id == deer, "death target is the victim");
	expect(ev.have_target_actor && ev.target_actor_id == mind, "death names the removed mind");
	expect(ev.have_target_kind && ev.target_kind == RULESET6_KIND_DEER, "death corpse kind");
	expect(ev.have_amount && ev.amount == 5, "death quantity");
	expect(ev.have_xy && ev.x == 100 && ev.y == 102, "death cell is the gm");
	expect(ev.have_source && strcmp(ev.source, "gm") == 0, "death source");
	expect(ev.have_detail && strcmp(ev.detail, "death") == 0, "death detail");

	expect(ruleset6_test_events_clear() == 0, "clear unit birth");
	post_birth(rs, image, gm, owner, 12, (uint16_t)RULESET6_KIND_UNIT, 100, 104, NULL);
	expect(ruleset6_test_last_result(&code, &target) == 0, "unit birth result");
	expect(code == (uint16_t)PROTO_RESULT_OK && target == 12u, "unit birth ok");
	chunk = image;
	obj = designation_at(chunk, 100, 104, RULESET6_KIND_UNIT);
	expect(obj != NULL, "unit published");
	if (obj == NULL)
		return;
	unit = obj->object_id;
	expect(obj->actor_id == PROTO_UNIT_ACTOR_BASE + unit, "unit token length 2 bound a mind");
	expect(ruleset6_test_stock(unit, 1) == 0, "stock one meat");
	expect(ruleset6_test_events_clear() == 0, "clear unit death");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DEATH, 100, 104);
	expect(ruleset6_test_body(unit, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0,
	       "read dead unit");
	expect(kind == RULESET6_KIND_DEAD_UNIT && minded == 0 && inv_n == 1 && qty == INT32_MIN,
	       "dead unit keeps its pack");
	expect(take_kind((uint16_t)SIM_EVENT_DEATH, 0, &ev) == 0, "unit death row");
	expect(ev.have_actor && ev.actor_id == gm && ev.have_entity &&
		       ev.entity_id == PROTO_PLAYER_OBJECT_BASE + gm && ev.have_target &&
		       ev.target_id == unit && ev.have_target_kind &&
		       ev.target_kind == RULESET6_KIND_DEAD_UNIT && !ev.have_amount &&
		       ev.have_xy && ev.x == 100 && ev.y == 102,
	       "unit death names the gm and the corpse");

	expect(ruleset6_test_events_clear() == 0, "clear destroy");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DESTROY, 100, 104);
	expect(count_kind((uint16_t)SIM_EVENT_ENTITY_DESTROYED) == 2, "item then body");
	expect(take_kind((uint16_t)SIM_EVENT_ENTITY_DESTROYED, 0, &item) == 0, "destroyed item");
	expect(take_kind((uint16_t)SIM_EVENT_ENTITY_DESTROYED, 1, &body) == 0, "destroyed body");
	expect(item.have_actor && item.actor_id == gm && item.have_entity &&
		       item.entity_id == PROTO_PLAYER_OBJECT_BASE + gm && item.have_entity_kind &&
		       item.entity_kind == RULESET6_KIND_PLAYER && item.have_target &&
		       item.target_id != unit && item.have_target_kind &&
		       item.target_kind == RULESET6_KIND_MEAT && item.have_xy && item.x == 100 &&
		       item.y == 102 && item.have_source && strcmp(item.source, "gm") == 0 &&
		       item.have_detail && strcmp(item.detail, "destroy") == 0,
	       "meat leaves before the corpse");
	expect(body.have_actor && body.actor_id == gm && body.have_entity &&
		       body.entity_id == PROTO_PLAYER_OBJECT_BASE + gm && body.have_target &&
		       body.target_id == unit && body.have_target_kind &&
		       body.target_kind == RULESET6_KIND_DEAD_UNIT && body.have_xy &&
		       body.x == 100 && body.y == 102 && body.have_source &&
		       strcmp(body.source, "gm") == 0,
	       "corpse destroy names the gm body");

	expect(ruleset6_test_place(RULESET6_KIND_HALL, NULL, 0, 100, 106, 0, 100, &hall) == 0,
	       "place hall");
	expect(ruleset6_test_events_clear() == 0, "clear hall death");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DEATH, 100, 106);
	expect(ruleset6_test_last_result(&code, &target) == 0, "hall death result");
	expect(code == (uint16_t)PROTO_RESULT_NOT_AFFORDED && target == 0, "hall death refused");
	expect(count_kind((uint16_t)SIM_EVENT_DEATH) == 0, "hall death logs nothing");
	expect(ruleset6_test_body(hall, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0,
	       "read hall");
	expect(kind == RULESET6_KIND_HALL && minded == 0, "hall stays a hall");
}

static void close_empty(const struct sim_ruleset *rs, void *image)
{
	struct proto_action tick;

	memset(&tick, 0, sizeof tick);
	rs->apply(image, &tick);
}

static void post_action(const struct sim_ruleset *rs, void *image, uint64_t actor, uint16_t action,
			int32_t x, int32_t y, uint64_t target)
{
	struct proto_action slot;

	memset(&slot, 0, sizeof slot);
	slot.actor_id = actor;
	slot.action_id = action;
	slot.x = x;
	slot.y = y;
	slot.target_id = target;
	rs->apply(image, &slot);
}

static int count_detail(uint16_t kind, const char *detail)
{
	uint32_t n = 0;
	uint32_t i;
	int found = 0;

	if (ruleset6_test_event_n(&n) != 0)
		return -1;
	for (i = 0; i < n; i++) {
		struct sim_event ev;

		if (ruleset6_test_event(i, &ev) != 0)
			continue;
		if (ev.kind == kind && ev.have_detail && strcmp(ev.detail, detail) == 0)
			found++;
	}
	return found;
}

static int take_detail(uint16_t kind, const char *detail, struct sim_event *out)
{
	uint32_t n = 0;
	uint32_t i;

	if (out == NULL || ruleset6_test_event_n(&n) != 0)
		return -1;
	for (i = 0; i < n; i++) {
		struct sim_event ev;

		if (ruleset6_test_event(i, &ev) != 0)
			continue;
		if (ev.kind == kind && ev.have_detail && strcmp(ev.detail, detail) == 0) {
			*out = ev;
			return 0;
		}
	}
	return -1;
}

static int take_contact(uint32_t target_kind, struct sim_event *out)
{
	uint32_t n = 0;
	uint32_t i;

	if (out == NULL || ruleset6_test_event_n(&n) != 0)
		return -1;
	for (i = 0; i < n; i++) {
		struct sim_event ev;

		if (ruleset6_test_event(i, &ev) != 0)
			continue;
		if (ev.kind == (uint16_t)SIM_EVENT_FIRST_CONTACT && ev.have_detail &&
		    strcmp(ev.detail, "contact") == 0 && ev.have_target_kind &&
		    ev.target_kind == target_kind) {
			*out = ev;
			return 0;
		}
	}
	return -1;
}

/* A painted hall is not first contact. Contact is the first 9x9 in
 * which that caste sees the kind. Harvest and deposit each score once.
 */
static void test_history(const struct sim_ruleset *rs, void *image)
{
	const struct proto_map6_chunk *chunk;
	const struct proto_map_object *obj;
	struct sim_event ev;
	char text[512];
	uint64_t gm = 42;
	uint64_t owner = PROTO_AGENT_ACTOR_BASE + 9ull;
	uint64_t hall = 0;
	uint64_t unit = 0;
	uint64_t deer = 0;
	uint64_t meat = 0;
	uint64_t mind = 0;
	uint64_t tick_now = 0;
	uint64_t world = 0;
	uint64_t agent = 0;
	uint16_t code = 0;
	uint32_t flag = 0;
	uint64_t result_target = 0;
	int32_t hall_qty = 0;
	uint32_t inv_n = 0;
	uint32_t kind = 0;
	uint32_t caste = 0;
	int minded = 0;

	paint(150, 150, 158, 154, PROTO_TERRAIN_PLAINS);
	paint(190, 190, 190, 190, PROTO_TERRAIN_PLAINS);
	close_empty(rs, image);
	expect(ruleset6_test_events_clear() == 0, "clear before paint contact");

	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_CREATE, 152, 150, RULESET6_KIND_HALL);
	expect(ruleset6_test_last_result(&code, &hall) == 0, "hall create result");
	expect(code == (uint16_t)PROTO_RESULT_OK, "hall create ok");
	chunk = image;
	obj = designation_at(chunk, 152, 150, RULESET6_KIND_HALL);
	expect(obj != NULL, "hall published");
	if (obj == NULL)
		return;
	hall = obj->object_id;
	expect(count_kind((uint16_t)SIM_EVENT_FIRST_CONTACT) == 0, "paint is not contact");

	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_CREATE, 190, 190, RULESET6_KIND_DEER);
	expect(count_kind((uint16_t)SIM_EVENT_FIRST_CONTACT) == 0, "far carcass is not contact");

	expect(ruleset6_test_events_clear() == 0, "clear before birth contact");
	post_birth(rs, image, gm, owner, 13, (uint16_t)RULESET6_KIND_UNIT, 152, 151, NULL);
	chunk = image;
	obj = designation_at(chunk, 152, 151, RULESET6_KIND_UNIT);
	expect(obj != NULL, "history unit published");
	if (obj == NULL)
		return;
	unit = obj->object_id;
	mind = PROTO_UNIT_ACTOR_BASE + unit;
	expect(count_detail((uint16_t)SIM_EVENT_FIRST_CONTACT, "contact") == 2, "two kinds");
	expect(take_contact(RULESET6_KIND_HALL, &ev) == 0, "hall contact");
	expect(ev.have_caste && ev.caste_id == 13u && ev.have_actor && ev.actor_id == mind &&
		       ev.have_entity && ev.entity_id == unit && ev.have_entity_kind &&
		       ev.entity_kind == RULESET6_KIND_UNIT && ev.have_target &&
		       ev.target_id == hall && !ev.have_target_actor && ev.have_source &&
		       strcmp(ev.source, "world") == 0 && sim_event_rank(&ev) == 1,
	       "hall contact names the hall");
	expect(take_contact(RULESET6_KIND_UNIT, &ev) == 0, "self contact");
	expect(ev.have_entity && ev.entity_id == unit && ev.have_entity_kind &&
		       ev.entity_kind == RULESET6_KIND_UNIT && ev.have_target &&
		       ev.target_id == unit && ev.have_target_actor &&
		       ev.target_actor_id == mind && ev.actor_id == mind,
	       "self contact names the unit");
	expect(count_kind((uint16_t)SIM_EVENT_ENTITY_CREATED) == 0, "seeing a hall is not a create");

	close_empty(rs, image);
	expect(count_detail((uint16_t)SIM_EVENT_FIRST_CONTACT, "contact") == 2,
	       "second view is quiet");

	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 153, 151, 5, 5, &deer) == 0,
	       "place history deer");
	expect(ruleset6_test_events_clear() == 0, "clear before deer contact");
	close_empty(rs, image);
	expect(count_detail((uint16_t)SIM_EVENT_FIRST_CONTACT, "contact") == 1, "deer contact");
	expect(take_contact(RULESET6_KIND_DEER, &ev) == 0 && ev.have_target &&
		       ev.target_id == deer && !ev.have_target_actor && ev.have_entity &&
		       ev.entity_id == unit && ev.have_entity_kind &&
		       ev.entity_kind == RULESET6_KIND_UNIT,
	       "deer contact names the carcass");

	expect(ruleset6_test_events_clear() == 0, "clear before bad harvest");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_HARVEST, 0, 0, 1);
	expect(take_kind((uint16_t)SIM_EVENT_COMMAND_REJECTED, 0, &ev) == 0, "harvest reject row");
	expect(ev.have_action && ev.action_id == (uint16_t)PROTO_ACTION_HARVEST &&
		       sim_event_rank(&ev) == 4,
	       "harvest reject ranks 4");

	expect(ruleset6_test_events_clear() == 0, "clear before harvest");
	expect(ruleset6_test_clock(&tick_now, &world) == 0, "harvest clock");
	expect(ruleset6_test_agent_version(unit, &agent) == 0, "harvest agent");
	expect(cap_text(text, sizeof text, tick_now, world, agent, mind, "harvest", deer,
			"history-harvest") > 0,
	       "harvest text");
	expect(ruleset6_test_capability(image, mind, text, &code, &flag) == 0, "history harvest");
	expect(code == (uint16_t)PROTO_RESULT_OK && flag == 0u, "history harvest ok");
	expect(count_kind((uint16_t)SIM_EVENT_ENTITY_CREATED) == 1, "one meat create");
	expect(count_detail((uint16_t)SIM_EVENT_INVENTORY_CHANGE, "harvest") == 1, "one harvest score");
	expect(take_kind((uint16_t)SIM_EVENT_ENTITY_CREATED, 0, &ev) == 0, "meat create");
	meat = ev.entity_id;
	expect(ev.have_detail && strcmp(ev.detail, "harvest") == 0 && sim_event_rank(&ev) == 2 &&
		       ev.have_target && ev.target_id == unit && ev.have_entity_kind &&
		       ev.entity_kind == RULESET6_KIND_MEAT && !ev.have_resource_kind,
	       "meat create stays existence");
	expect(take_detail((uint16_t)SIM_EVENT_INVENTORY_CHANGE, "harvest", &ev) == 0, "harvest row");
	expect(!ev.have_action && ev.have_amount && ev.amount == 1 && ev.have_entity_kind &&
		       ev.entity_kind == RULESET6_KIND_DEER && ev.have_resource_kind &&
		       ev.resource_kind == RULESET6_KIND_MEAT && ev.have_entity &&
		       ev.entity_id == deer && ev.have_target && ev.target_id == unit &&
		       ev.have_old && strcmp(ev.old_value, "5") == 0 && ev.have_new &&
		       strcmp(ev.new_value, "4") == 0 && ev.have_source &&
		       strcmp(ev.source, "agent") == 0 && ev.have_caste && ev.caste_id == 13u &&
		       ev.have_xy && ev.x == 152 && ev.y == 151 && sim_event_rank(&ev) == 3,
	       "harvest score");

	close_empty(rs, image);
	expect(ruleset6_test_events_clear() == 0, "clear before deposit");
	expect(ruleset6_test_clock(&tick_now, &world) == 0, "deposit clock");
	expect(ruleset6_test_agent_version(unit, &agent) == 0, "deposit agent");
	expect(cap_text(text, sizeof text, tick_now, world, agent, mind, "deposit", meat,
			"history-deposit") > 0,
	       "deposit text");
	expect(ruleset6_test_capability(image, mind, text, &code, &flag) == 0, "history deposit");
	expect(code == (uint16_t)PROTO_RESULT_OK && flag == 0u, "history deposit ok");
	expect(count_detail((uint16_t)SIM_EVENT_INVENTORY_CHANGE, "deposit") == 1, "one deposit score");
	expect(count_kind((uint16_t)SIM_EVENT_ENTITY_CREATED) == 0, "deposit creates nothing");
	expect(take_detail((uint16_t)SIM_EVENT_INVENTORY_CHANGE, "deposit", &ev) == 0, "deposit row");
	expect(!ev.have_action && ev.have_amount && ev.amount == 1 && ev.have_entity_kind &&
		       ev.entity_kind == RULESET6_KIND_UNIT && ev.have_resource_kind &&
		       ev.resource_kind == RULESET6_KIND_MEAT && ev.have_entity &&
		       ev.entity_id == unit && ev.have_target && ev.target_id == hall &&
		       ev.have_target_kind && ev.target_kind == RULESET6_KIND_HALL && !ev.have_old &&
		       !ev.have_new && ev.have_source && strcmp(ev.source, "agent") == 0 &&
		       sim_event_rank(&ev) == 3,
	       "deposit score");
	expect(count_kind((uint16_t)SIM_EVENT_ENTITY_DESTROYED) == 0, "deposit keeps the meat");
	expect(ruleset6_test_qty(hall, &hall_qty) == 0 && hall_qty == 0, "hall quantity stays");

	close_empty(rs, image);
	expect(ruleset6_test_events_clear() == 0, "clear before withdraw");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_WITHDRAW, 0, 0, meat);
	expect(ruleset6_test_last_result(&code, &result_target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_OK,
	       "withdraw ok");
	expect(count_detail((uint16_t)SIM_EVENT_INVENTORY_CHANGE, "withdraw") == 1,
	       "one withdraw score");
	expect(count_kind((uint16_t)SIM_EVENT_ENTITY_DESTROYED) == 0, "withdraw destroys nothing");
	expect(take_detail((uint16_t)SIM_EVENT_INVENTORY_CHANGE, "withdraw", &ev) == 0,
	       "withdraw row");
	expect(!ev.have_action && ev.have_amount && ev.amount == 1 && ev.have_entity &&
		       ev.entity_id == hall && ev.have_entity_kind &&
		       ev.entity_kind == RULESET6_KIND_HALL && ev.have_target &&
		       ev.target_id == unit && ev.have_resource_kind &&
		       ev.resource_kind == RULESET6_KIND_MEAT && !ev.have_old && !ev.have_new &&
		       sim_event_rank(&ev) == 3,
	       "withdraw score");
	expect(ruleset6_test_body(unit, &kind, &mind, &caste, &inv_n, &hall_qty, &minded) == 0 &&
		       inv_n == 1,
	       "meat returns to the pack");

	expect(ruleset6_test_events_clear() == 0, "clear before terrain");
	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN, 150, 150,
		    PROTO_TERRAIN_FOREST);
	expect(count_detail((uint16_t)SIM_EVENT_COMMAND_ACCEPTED, "terrain") == 1, "one terrain edit");
	expect(take_detail((uint16_t)SIM_EVENT_COMMAND_ACCEPTED, "terrain", &ev) == 0, "terrain row");
	expect(ev.have_xy && ev.x == 150 && ev.y == 150 && ev.have_amount && ev.amount == 4 &&
		       ev.have_old && strcmp(ev.old_value, "3") == 0 && ev.have_new &&
		       strcmp(ev.new_value, "4") == 0 && ev.have_source &&
		       strcmp(ev.source, "gm") == 0 && sim_event_rank(&ev) == 5,
	       "terrain rank");
	expect(ruleset6_test_events_clear() == 0, "clear before same terrain");
	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN, 150, 150,
		    PROTO_TERRAIN_FOREST);
	expect(count_detail((uint16_t)SIM_EVENT_COMMAND_ACCEPTED, "terrain") == 0,
	       "same terrain writes nothing");
}

/* A player or a unit, living or dead, is not cargo. A dead player is
 * offered nothing, and destroying that corpse still names the account.
 */
static void test_cargo(const struct sim_ruleset *rs, void *image)
{
	uint64_t gm = 42;
	uint64_t player = 9;
	uint64_t dead = 8;
	uint64_t unit = 0;
	uint64_t packed = 0;
	uint64_t meat = 0;
	uint64_t mind = 0;
	uint64_t bodies[4];
	uint32_t kinds[4];
	uint32_t afford_n = 1;
	uint16_t code = 0;
	uint64_t target = 1;
	uint32_t i;

	paint(180, 180, 184, 184, PROTO_TERRAIN_PLAINS);
	expect(ruleset6_test_gm(180, 180, player) == 0, "cargo player");
	expect(ruleset6_test_place(RULESET6_KIND_HALL, NULL, 0, 181, 180, 0, 8, &bodies[0]) == 0,
	       "cargo hall");
	expect(ruleset6_test_unit(180, 181, 22, &unit) == 0, "cargo neighbor");
	mind = PROTO_UNIT_ACTOR_BASE + unit;
	kinds[0] = RULESET6_KIND_PLAYER;
	kinds[1] = RULESET6_KIND_DEAD_PLAYER;
	kinds[2] = RULESET6_KIND_UNIT;
	kinds[3] = RULESET6_KIND_DEAD_UNIT;
	expect(ruleset6_test_place(kinds[0], NULL, 0, 181, 181, 0, 0, &bodies[0]) == 0,
	       "place player body");
	expect(ruleset6_test_place(kinds[1], NULL, 0, 182, 180, 0, 0, &bodies[1]) == 0,
	       "place dead player");
	expect(ruleset6_test_place(kinds[2], NULL, 0, 182, 181, 0, 0, &bodies[2]) == 0,
	       "place unit body");
	expect(ruleset6_test_place(kinds[3], NULL, 0, 182, 182, 0, 0, &bodies[3]) == 0,
	       "place dead unit");
	expect(ruleset6_test_give(player, RULESET6_KIND_UNIT, "body", 4, 1, &packed) == 0,
	       "pack a unit");
	expect(ruleset6_test_give(player, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0, "pack meat");
	close_empty(rs, image);
	for (i = 0; i < 4; i++) {
		expect(!ruleset6_test_afford_has(player, (uint16_t)PROTO_ACTION_PICKUP, bodies[i]),
		       "body is not a pickup");
		post_action(rs, image, player, (uint16_t)PROTO_ACTION_PICKUP, 181, 181, bodies[i]);
		expect(ruleset6_test_last_result(&code, &target) == 0 &&
			       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
		       "pickup of a body is refused");
	}
	expect(!ruleset6_test_afford_has(player, (uint16_t)PROTO_ACTION_DROP, packed),
	       "unit is not a drop");
	expect(!ruleset6_test_afford_has(player, (uint16_t)PROTO_ACTION_DEPOSIT, packed),
	       "unit is not a deposit");
	post_action(rs, image, player, (uint16_t)PROTO_ACTION_DROP, 183, 180, packed);
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "drop of a unit is refused");
	post_action(rs, image, player, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, packed);
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "deposit of a unit is refused");
	expect(!ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_WITHDRAW, meat),
	       "a living pack is not a withdraw source");

	expect(ruleset6_test_gm(184, 184, dead) == 0, "plant doomed player");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DEATH, 184, 184);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK &&
		       target == 0,
	       "player death leaves the socket");
	close_empty(rs, image);
	expect(ruleset6_test_afford_n(dead, &afford_n) == 0 && afford_n == 0,
	       "a dead player is offered nothing");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DESTROY, 184, 184);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK &&
		       target == dead,
	       "destroying the corpse reports the account");
}

int main(void)
{
	const char *path = "/home/gamed/testgame7/sim/testgame7_200x200.str";
	const struct sim_ruleset *rs = sim_ruleset6_export();
	const struct proto_map6_chunk *chunk;
	const struct proto_map6_cell *mapcells;
	struct proto_view6_window win;
	struct proto_map6_cell view[PROTO_VIEW6_CELLS];
	struct proto_action tick;
	unsigned char *saved = NULL;
	void *image = NULL;
	uint64_t nbytes = 0;
	size_t saved_n = 0;
	struct proto_store6_hdr store;
	struct proto_map6_chunk hdr;
	struct proto_map6_cell cell;

	if (rs == NULL || rs->load == NULL || rs->apply == NULL || rs->save == NULL) {
		fprintf(stderr, "fail: export\n");
		return 1;
	}
	if (rs->load(path, &image, &nbytes) != 0 || image == NULL) {
		fprintf(stderr, "fail: load\n");
		return 1;
	}
	chunk = image;
	expect(chunk->magic == PROTO_MAP6_MAGIC, "map magic");
	expect(chunk->version == (uint16_t)PROTO_MAP6_VERSION, "map version");
	expect(chunk->world_gen == 1u, "world_gen");
	expect(chunk->cell_count == 40000u, "cell_count");
	expect(nbytes == proto_map6_image_bytes(40000u), "image bytes");
	mapcells = (const struct proto_map6_cell *)(chunk + 1);
	expect(mapcells[0].x == 0 && mapcells[0].y == 0, "origin cell");
	expect(mapcells[0].terrain_id == 2u && mapcells[0].watermark == 0, "coast watermark");
	expect(mapcells[39999].x == 199 && mapcells[39999].y == 199, "last cell");

	memset(&win, 0, sizeof win);
	memset(view, 0, sizeof view);
	expect(ruleset6_extract_viewport(image, 0, 0, &win, view) == 0, "extract");
	expect(win.origin_x == -4 && win.origin_y == -4, "origin");
	expect(win.publisher == 0 && win.world_gen == 1u, "window identity");
	expect(view[0].x == -4 && view[0].y == -4, "outside coord");
	expect(view[0].terrain_id == 0 && view[0].watermark == 0, "outside empty");
	expect(view[4 * 9 + 4].x == 0 && view[4 * 9 + 4].y == 0, "center coord");
	expect(view[4 * 9 + 4].terrain_id == 2u && view[4 * 9 + 4].watermark == 0,
	       "center terrain");

	memset(&tick, 0, sizeof tick);
	rs->apply(image, &tick);
	expect(ruleset6_test_set_terrain(0, 0, 3u) == 0, "set terrain");
	rs->apply(image, &tick);
	chunk = image;
	mapcells = (const struct proto_map6_cell *)(chunk + 1);
	expect(chunk->world_gen == 1u, "world_gen holds");
	expect(mapcells[0].terrain_id == 3u && mapcells[0].watermark == 1u, "stamped");

	test_slope();
	test_room(rs, image);
	test_same_tick(rs, image);
	test_lives(rs, image);
	test_history(rs, image);
	test_cargo(rs, image);

	rs->set_persist(1);
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "save");
	expect(saved_n >= sizeof store + sizeof hdr + sizeof cell, "save size");
	memcpy(&store, saved, sizeof store);
	expect(store.magic == PROTO_STORE6_MAGIC && store.version == (uint16_t)PROTO_STORE6_VERSION,
	       "store magic");
	expect(store.section_count == 2, "sections");
	memcpy(&hdr, saved + 64, sizeof hdr);
	expect(hdr.magic == PROTO_MAP6_MAGIC && hdr.world_gen == 1u, "saved world");
	expect(hdr.cell_count == 40000u && hdr.objects_reserved == 0, "saved cells");
	memcpy(&cell, saved + 64 + sizeof hdr, sizeof cell);
	expect(cell.x == 0 && cell.y == 0 && cell.terrain_id == 3u && cell.watermark == 1u,
	       "saved watermark");

	free(saved);
	free(image);
	if (fails != 0) {
		fprintf(stderr, "%d failed\n", fails);
		return 1;
	}
	printf("ruleset6_test ok\n");
	return 0;
}
