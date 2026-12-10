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
int ruleset6_test_set_agent_version(uint64_t object_id, uint64_t version);
int ruleset6_test_last_agent(uint64_t *out);
int ruleset6_test_qty(uint64_t object_id, int32_t *out);
int ruleset6_test_capability(void *image, uint64_t actor, const char *text, uint16_t *code,
			     uint32_t *flag);
int ruleset6_test_gm(int32_t x, int32_t y, uint64_t account);
int ruleset6_test_give(uint64_t account, uint32_t kind, const char *name, uint16_t name_len,
		       int32_t qty, uint64_t *out_id);
int ruleset6_test_body(uint64_t object_id, uint32_t *kind, uint64_t *actor, uint32_t *caste,
		       uint32_t *inv_n, int32_t *qty, int *minded);
int ruleset6_test_set_empty_pack(uint64_t object_id);
int ruleset6_test_has_pack(uint64_t object_id, uint32_t *n);
int ruleset6_test_afford_has(uint64_t actor, uint16_t action, uint64_t entity);
int ruleset6_test_afford_n(uint64_t actor, uint32_t *out);
int ruleset6_test_events_clear(void);
int ruleset6_test_event_n(uint32_t *out);
int ruleset6_test_event(uint32_t index, struct sim_event *out);
int ruleset6_test_last_result(uint16_t *code, uint64_t *target);
int ruleset6_test_result(uint32_t index, uint16_t *action, uint16_t *code, uint64_t *target);
int ruleset6_test_held(uint64_t object_id, uint32_t index, uint64_t *out_id);
int ruleset6_test_account(uint64_t object_id, uint64_t *out);
int ruleset6_test_tuck(uint64_t holder_id, uint32_t kind, const char *name, uint16_t name_len,
		       int32_t qty, uint64_t *out_id);
int ruleset6_test_move_into(uint64_t holder_id, uint64_t object_id);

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

static void test_keep_right(void)
{
	uint64_t unit = 0;
	uint64_t block = 0;
	uint16_t action = 0;

	paint(48, 48, 64, 54, PROTO_TERRAIN_PLAINS);
	expect(ruleset6_test_place(RULESET6_KIND_UNIT, NULL, 0, 50, 50, 0, 0, &unit) == 0,
	       "place east unit");
	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 51, 50, 1, 1, &block) == 0,
	       "place east block");
	expect(ruleset6_test_toward(unit, 54, 50, &action) == 0, "east toward");
	expect(action == (uint16_t)PROTO_ACTION_S, "eastbound keeps right");

	expect(ruleset6_test_place(RULESET6_KIND_UNIT, NULL, 0, 60, 50, 0, 0, &unit) == 0,
	       "place west unit");
	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 59, 50, 1, 1, &block) == 0,
	       "place west block");
	action = 0;
	expect(ruleset6_test_toward(unit, 56, 50, &action) == 0, "west toward");
	expect(action == (uint16_t)PROTO_ACTION_W, "westbound keeps right");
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

static const struct proto_map6_cargo_pack *map6_pack(const struct proto_map6_chunk *chunk,
						    uint64_t key)
{
	const struct proto_map6_tail *tail = map6_tail(chunk);
	const struct proto_map6_pub *pubs = (const struct proto_map6_pub *)(tail + 1);
	const struct proto_map6_result *results =
		(const struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
	const struct proto_map6_cargos *cargos =
		(const struct proto_map6_cargos *)(results + PROTO_MAP6_RESULT_CAP);
	uint32_t i;
	uint32_t n;

	n = cargos->pack_count;
	if (n > PROTO_MAP6_CARGO_PACKS)
		return NULL;
	for (i = 0; i < n; i++) {
		if (cargos->packs[i].account_id == key)
			return &cargos->packs[i];
	}
	return NULL;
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

/* A hall publishes a pack. Room is count against cap. Quantity
 * does not fill a slot. Eight ids leave count == cap. Flags stay
 * clear. Claim restamps that caste and publishes nothing.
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
	expect(obj != NULL && obj->flags == 0, "open hall flags");
	{
		const struct proto_map6_cargo_pack *pack =
			map6_pack(chunk, proto_cargo_container_key(open_id));

		expect(pack != NULL && pack->count == 0 && pack->cap == PROTO_MAP6_CARGO_CAP,
		       "open hall pack");
	}
	obj = map6_object(chunk, full_id);
	expect(obj != NULL && obj->flags == 0, "full quantity leaves flags clear");
	{
		const struct proto_map6_cargo_pack *pack =
			map6_pack(chunk, proto_cargo_container_key(full_id));

		expect(pack != NULL && pack->count == 0 && pack->cap == PROTO_MAP6_CARGO_CAP,
		       "full quantity still has a slot");
	}
	obj = map6_object(chunk, packed_id);
	expect(obj != NULL && obj->flags == 0, "packed hall flags");
	{
		const struct proto_map6_cargo_pack *pack =
			map6_pack(chunk, proto_cargo_container_key(packed_id));

		expect(pack != NULL && pack->count == pack->cap &&
			       pack->cap == PROTO_MAP6_CARGO_CAP,
		       "eight ids fill the pack");
	}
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

static int cap_packet(char *dst, size_t cap, uint64_t tick, uint64_t expiry, uint64_t world,
		      uint64_t agent, uint64_t actor, const char *afford, uint64_t target,
		      const char *token)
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
		     (unsigned long long)expiry, afford, (unsigned long long)target, token);
	if (n < 0 || (size_t)n >= cap)
		return -1;
	return n;
}

static int cap_text(char *dst, size_t cap, uint64_t tick, uint64_t world, uint64_t agent,
		    uint64_t actor, const char *afford, uint64_t target, const char *token)
{
	return cap_packet(dst, cap, tick, tick + 8u, world, agent, actor, afford, target, token);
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

	expect(ruleset6_test_clock(&tick_now, &world) == 0, "clock before verb");
	expect(ruleset6_test_agent_version(harvester, &agent) == 0, "harvester agent before verb");
	expect(cap_text(text, sizeof text, tick_now, world, agent, harvest_actor, "harvest", deer,
			"one") > 0,
	       "verb text");
	{
		struct proto_action verb;
		uint32_t results = 0;

		memset(&tick, 0, sizeof tick);
		tick.actor_id = harvest_actor;
		tick.seq = 4;
		expect(ruleset6_capability_verb(image, &tick, (const uint8_t *)text,
						(uint32_t)strlen(text), &verb) == 0,
		       "harvest capability is a verb");
		expect(verb.action_id == (uint16_t)PROTO_ACTION_HARVEST && verb.target_id == deer &&
			       verb.x == 0 && verb.y == 0 && verb.seq == 4 &&
			       verb.actor_id == harvest_actor && verb.token_len == 3 &&
			       memcmp(verb.resume_token, "one", 3) == 0,
		       "verb names the harvest");
		expect(ruleset6_test_qty(deer, &qty) == 0 && qty == 5, "verb does not cut the deer");
		expect(ruleset6_test_result_n(&results) == 0 && results == 0,
		       "verb records nothing");
		expect(cap_text(text, sizeof text, tick_now, world, agent, walker_actor, "move-to",
				mark, "one") > 0,
		       "move verb text");
		expect(ruleset6_capability_verb(image, &tick, (const uint8_t *)text,
						(uint32_t)strlen(text), &verb) == 1,
		       "move stays on the actor leaf");
		expect(ruleset6_test_result_n(&results) == 0 && results == 0,
		       "move verb records nothing");
		{
			uint64_t named = 0;

			expect(ruleset6_capability_move(image, &tick, (const uint8_t *)text,
							(uint32_t)strlen(text), &named) == 0,
			       "current move names the target");
			expect(named == mark, "move target is the mark");
			expect(ruleset6_test_result_n(&results) == 0 && results == 0,
			       "current move records nothing");
		}
	}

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
	{
		struct proto_action stale;
		uint64_t named = 0;
		uint32_t before = 0;
		uint32_t after = 0;

		memset(&stale, 0, sizeof stale);
		stale.actor_id = walker_actor;
		stale.seq = 11;
		expect(ruleset6_test_result_n(&before) == 0, "count before stale move");
		expect(ruleset6_capability_move(image, &stale, (const uint8_t *)text,
						(uint32_t)strlen(text), &named) == 2,
		       "stale move records");
		expect(ruleset6_test_result_n(&after) == 0 && after == before + 1u,
		       "stale move adds one result");
		expect(ruleset6_test_at(walker, &sx, &sy) == 0 && sx == wx + 1 && sy == wy,
		       "stale move stayed");
	}
	expect(ruleset6_test_capability(image, walker_actor, text, &code, &flag) == 0,
	       "agent stale result");
	expect(code == (uint16_t)PROTO_VIEW_REJECT_STALE && flag == 1u, "agent behind is stale");
	expect(ruleset6_test_at(walker, &sx, &sy) == 0 && sx == wx + 1 && sy == wy,
	       "agent stale stayed");

	rs->apply(image, &tick);
	expect(ruleset6_test_clock(&tick_now, &opened) == 0 && opened > world, "tick opened ahead");
	{
		const struct proto_map6_tail *kept = map6_tail(image);
		const struct proto_map6_pub *pubs = (const struct proto_map6_pub *)(kept + 1);
		const struct proto_map6_result *rows =
			(const struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
		int saw = 0;
		uint32_t ri;

		expect(kept->result_count >= 2u, "prior results stay published");
		for (ri = 0; ri < kept->result_count && ri < PROTO_MAP6_RESULT_CAP; ri++) {
			if (rows[ri].token_len == 13 &&
			    memcmp(rows[ri].resume_token, "harvest-token", 13) == 0)
				saw = 1;
		}
		expect(saw, "harvest echo survives the next publish");
	}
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
	post_birth(rs, image, gm, owner, 11, 0, 100, 100, NULL);
	expect(ruleset6_test_last_result(&code, &target) == 0, "bad birth result");
	expect(code == (uint16_t)PROTO_RESULT_NOT_AFFORDED, "kind 0 birth refused");
	expect(count_kind((uint16_t)SIM_EVENT_BIRTH) == 0, "kind 0 birth logs nothing");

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
	{
		const struct proto_map6_cargo_pack *pack = map6_pack(chunk, obj->actor_id);

		expect(pack != NULL && pack->count == 0 && pack->cap == PROTO_MAP6_CARGO_CAP,
		       "born unit publishes an empty pack");
	}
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

/* A hall is not cargo. Every other kind is. A dead login player
 * is offered nothing, and destroying that corpse still names the
 * account. A living pack is a withdraw source.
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
	uint64_t hall = 0;
	uint64_t body30 = 0;
	uint64_t body40 = 0;
	uint64_t body51 = 0;
	uint64_t bag = 0;
	uint32_t afford_n = 1;
	uint16_t code = 0;
	uint64_t target = 1;
	uint32_t kind = 0;
	uint64_t actor = 0;
	uint32_t caste = 0;
	uint32_t inv_n = 0;
	int32_t qty = 0;
	int minded = 0;

	paint(179, 179, 184, 184, PROTO_TERRAIN_PLAINS);
	expect(ruleset6_test_gm(180, 180, player) == 0, "cargo player");
	expect(ruleset6_test_place(RULESET6_KIND_HALL, NULL, 0, 181, 180, 0, 8, &hall) == 0,
	       "cargo hall");
	expect(ruleset6_test_unit(180, 181, 22, &unit) == 0, "cargo neighbor");
	mind = PROTO_UNIT_ACTOR_BASE + unit;
	expect(ruleset6_test_place(RULESET6_KIND_PLAYER, NULL, 0, 181, 181, 0, 0, &body30) == 0,
	       "place player body");
	expect(ruleset6_test_place(RULESET6_KIND_UNIT, NULL, 0, 181, 179, 0, 0, &body40) == 0,
	       "place unit body");
	expect(ruleset6_test_place(RULESET6_KIND_DEER, NULL, 0, 180, 179, 0, 0, &body51) == 0,
	       "place deer corpse");
	expect(ruleset6_test_place(RULESET6_KIND_BAG, NULL, 0, 179, 180, 0, 0, &bag) == 0,
	       "place bag");
	expect(ruleset6_test_give(player, RULESET6_KIND_UNIT, "body", 4, 1, &packed) == 0,
	       "pack a unit");
	expect(ruleset6_test_give(player, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0, "pack meat");
	close_empty(rs, image);
	expect(!ruleset6_test_afford_has(player, (uint16_t)PROTO_ACTION_PICKUP, hall),
	       "a hall is not a pickup");
	post_action(rs, image, player, (uint16_t)PROTO_ACTION_PICKUP, 181, 180, hall);
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "pickup of a hall is refused");
	expect(ruleset6_test_afford_has(player, (uint16_t)PROTO_ACTION_PICKUP, body30),
	       "a player body is a pickup");
	post_action(rs, image, player, (uint16_t)PROTO_ACTION_PICKUP, 181, 181, body30);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "pickup of a player body");
	expect(ruleset6_test_afford_has(player, (uint16_t)PROTO_ACTION_PICKUP, body40),
	       "a unit body is a pickup");
	post_action(rs, image, player, (uint16_t)PROTO_ACTION_PICKUP, 181, 179, body40);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "pickup of a unit body");
	expect(ruleset6_test_afford_has(player, (uint16_t)PROTO_ACTION_PICKUP, body51),
	       "a deer corpse is a pickup");
	post_action(rs, image, player, (uint16_t)PROTO_ACTION_PICKUP, 180, 179, body51);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "pickup of a deer corpse");
	expect(ruleset6_test_afford_has(player, (uint16_t)PROTO_ACTION_PICKUP, bag),
	       "a bag is a pickup");
	post_action(rs, image, player, (uint16_t)PROTO_ACTION_PICKUP, 179, 180, bag);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "pickup of a bag");
	expect(ruleset6_test_afford_has(player, (uint16_t)PROTO_ACTION_DROP, packed),
	       "a carried unit is a drop");
	post_action(rs, image, player, (uint16_t)PROTO_ACTION_DROP, 181, 181, packed);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "drop of a unit");
	expect(ruleset6_test_body(packed, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       kind == RULESET6_KIND_UNIT,
	       "dropped unit keeps its kind");
	close_empty(rs, image);
	expect(ruleset6_test_afford_has(player, (uint16_t)PROTO_ACTION_DEPOSIT, body40),
	       "a carried unit is a deposit");
	post_action(rs, image, player, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, body40);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "deposit of a unit");
	expect(ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_WITHDRAW, meat),
	       "a living pack is a withdraw source");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_WITHDRAW, 0, 0, meat);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "withdraw from a living player");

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

static int scan_has(const struct sim_ruleset *rs, void *image, uint64_t gm, int32_t x, int32_t y,
		    const char *needle)
{
	struct proto_scan_text scan;

	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_SCAN, x, y);
	memset(&scan, 0, sizeof scan);
	ruleset6_take_scan(&scan);
	if (scan.nbytes == 0 || scan.nbytes > PROTO_SCAN_MAX)
		return 0;
	return strstr((char *)scan.bytes, needle) != NULL;
}

/* Create plants 51, 20, and 22 with their shapes, and every other
 * kind as a bare body. Birth accepts that kind and attaches a mind.
 * Death follows the even-kind rule. A bag is a deposit container.
 */
static void test_shapes(const struct sim_ruleset *rs, void *image)
{
	const struct proto_map6_chunk *chunk;
	const struct proto_map_object *obj;
	struct sim_event ev;
	uint64_t gm = 42;
	uint64_t owner = PROTO_AGENT_ACTOR_BASE + 9ull;
	uint64_t meat = 0;
	uint64_t bag = 0;
	uint64_t hall = 0;
	uint64_t empty40 = 0;
	uint64_t empty50 = 0;
	uint64_t empty32 = 0;
	uint64_t born = 0;
	uint64_t mind = 0;
	uint64_t held = 0;
	uint64_t inner = 0;
	uint32_t kind = 0;
	uint64_t actor = 0;
	uint32_t caste = 0;
	uint32_t inv_n = 0;
	int32_t qty = 0;
	int minded = 0;
	uint16_t code = 0;
	uint64_t target = 1;

	paint(160, 160, 168, 169, PROTO_TERRAIN_PLAINS);
	expect(ruleset6_test_set_terrain(160, 169, PROTO_TERRAIN_COAST) == 0, "paint coast");
	expect(scan_has(rs, image, gm, 160, 169, "terrain 2 coast"), "coast word");

	expect(ruleset6_test_events_clear() == 0, "clear create 0");
	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_CREATE, 160, 160, 0);
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "create 0 refused");

	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_CREATE, 160, 160, RULESET6_KIND_MEAT);
	expect(ruleset6_test_last_result(&code, &meat) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "create meat");
	chunk = image;
	obj = designation_at(chunk, 160, 160, RULESET6_KIND_MEAT);
	expect(obj != NULL, "meat published");
	if (obj == NULL)
		return;
	meat = obj->object_id;
	expect(ruleset6_test_body(meat, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       kind == RULESET6_KIND_MEAT && actor == 0 && inv_n == 0 &&
		       qty == INT32_MIN && minded == 0,
	       "meat is a bare body");
	expect(scan_has(rs, image, gm, 160, 160, "pack 0\n") &&
		       !scan_has(rs, image, gm, 160, 160, "pack 0/8"),
	       "meat has no pack");

	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_CREATE, 160, 161, RULESET6_KIND_BAG);
	chunk = image;
	obj = designation_at(chunk, 160, 161, RULESET6_KIND_BAG);
	expect(obj != NULL && obj->flags == 0, "bag flag");
	if (obj == NULL)
		return;
	bag = obj->object_id;
	{
		const struct proto_map6_cargo_pack *pack =
			map6_pack(chunk, proto_cargo_container_key(bag));

		expect(pack != NULL && pack->count == 0 && pack->cap == PROTO_MAP6_CARGO_CAP,
		       "open bag pack");
	}
	expect(ruleset6_test_body(bag, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       kind == RULESET6_KIND_BAG && minded == 0 && inv_n == 0 && qty == 0,
	       "bag stores no mind");
	expect(scan_has(rs, image, gm, 160, 161, "bag ") &&
		       scan_has(rs, image, gm, 160, 161, "pack 0/8"),
	       "bag scan");

	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_CREATE, 160, 164, RULESET6_KIND_UNIT);
	chunk = image;
	obj = designation_at(chunk, 160, 164, RULESET6_KIND_UNIT);
	expect(obj != NULL && obj->actor_id == 0, "empty unit");
	if (obj == NULL)
		return;
	empty40 = obj->object_id;
	expect(ruleset6_test_events_clear() == 0, "clear empty death");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DEATH, 160, 164);
	expect(ruleset6_test_body(empty40, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       kind == RULESET6_KIND_DEAD_UNIT && minded == 0,
	       "empty 40 becomes 41");
	expect(take_kind((uint16_t)SIM_EVENT_DEATH, 0, &ev) == 0 && ev.have_target &&
		       ev.target_id == empty40 && !ev.have_target_actor && ev.have_target_kind &&
		       ev.target_kind == RULESET6_KIND_DEAD_UNIT && !ev.have_amount,
	       "empty death names no mind");

	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_CREATE, 160, 165, RULESET6_KIND_DEER_LIVE);
	chunk = image;
	obj = designation_at(chunk, 160, 165, RULESET6_KIND_DEER_LIVE);
	expect(obj != NULL, "empty deer");
	if (obj == NULL)
		return;
	empty50 = obj->object_id;
	expect(ruleset6_test_events_clear() == 0, "clear empty deer death");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DEATH, 160, 165);
	expect(ruleset6_test_body(empty50, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       kind == RULESET6_KIND_DEER && qty == 5 && minded == 0,
	       "empty 50 becomes 51");
	expect(take_kind((uint16_t)SIM_EVENT_DEATH, 0, &ev) == 0 && !ev.have_target_actor &&
		       ev.have_amount && ev.amount == 5,
	       "empty deer death still counts 5");

	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_CREATE, 160, 166, 32);
	chunk = image;
	obj = designation_at(chunk, 160, 166, 32u);
	expect(obj != NULL, "kind 32");
	if (obj == NULL)
		return;
	empty32 = obj->object_id;
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DEATH, 160, 166);
	expect(ruleset6_test_body(empty32, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       kind == 33u && minded == 0,
	       "32 becomes 33");

	post_action(rs, image, gm, (uint16_t)PROTO_ACTION_CREATE, 160, 167, RULESET6_KIND_DEAD_PLAYER);
	expect(ruleset6_test_events_clear() == 0, "clear odd death");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DEATH, 160, 167);
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "odd corpse death refused");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DEATH, 160, 161);
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "bag death refused");
	expect(ruleset6_test_body(bag, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       kind == RULESET6_KIND_BAG,
	       "bag stays a bag");

	close_empty(rs, image);
	expect(ruleset6_test_afford_has(gm, (uint16_t)PROTO_ACTION_CREATE, 0),
	       "create stays offered");
	expect(!ruleset6_test_afford_has(gm, (uint16_t)PROTO_ACTION_CREATE, RULESET6_KIND_DEER),
	       "create has no designation menu");

	expect(ruleset6_test_events_clear() == 0, "clear bag birth");
	post_birth(rs, image, gm, owner, 14, (uint16_t)RULESET6_KIND_BAG, 161, 160, NULL);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "bag birth");
	chunk = image;
	obj = designation_at(chunk, 161, 160, RULESET6_KIND_BAG);
	expect(obj != NULL && obj->object_id < PROTO_PLAYER_OBJECT_BASE && obj->actor_id != 0,
	       "born bag is a minded body");
	if (obj == NULL)
		return;
	born = obj->object_id;
	expect(ruleset6_test_body(born, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       minded == 1 && actor == PROTO_UNIT_ACTOR_BASE + born,
	       "bag birth attaches a mind");
	post_cell(rs, image, gm, (uint16_t)PROTO_ACTION_DEATH, 161, 160);
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "minded bag does not die");

	post_birth(rs, image, gm, owner, 15, (uint16_t)RULESET6_KIND_PLAYER, 161, 161, NULL);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "birth 30");
	chunk = image;
	obj = designation_at(chunk, 161, 161, RULESET6_KIND_PLAYER);
	expect(obj != NULL && obj->object_id < PROTO_PLAYER_OBJECT_BASE && obj->actor_id != 0,
	       "birth 30 is not a login body");

	/* 160,162 sees the bag at 160,161 and not the born bag at 161,160.
	 * Account 7 stands on 161,162, one step from that unit.
	 */
	expect(ruleset6_test_gm(161, 162, 7) == 0, "pocket player");
	expect(ruleset6_test_give(7, RULESET6_KIND_MEAT, "meat", 4, 1, &held) == 0, "pocket meat");
	expect(ruleset6_test_unit(160, 162, 16, &born) == 0, "deposit unit");
	mind = PROTO_UNIT_ACTOR_BASE + born;
	close_empty(rs, image);
	expect(!ruleset6_test_afford_has(7, (uint16_t)PROTO_ACTION_WITHDRAW, held),
	       "a pack is not its own withdraw source");
	post_action(rs, image, 7, (uint16_t)PROTO_ACTION_WITHDRAW, 0, 0, held);
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "self withdraw refused");
	expect(ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_WITHDRAW, held),
	       "a living player pack is a withdraw source");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_WITHDRAW, 0, 0, held);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "withdraw from a living player");
	expect(ruleset6_test_body(born, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       inv_n == 1,
	       "unit holds the meat");
	close_empty(rs, image);
	expect(ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_DEPOSIT, held),
	       "one bag offers deposit");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, held);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "deposit into a bag");
	expect(ruleset6_test_body(bag, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       inv_n == 1,
	       "bag holds the meat");

	expect(ruleset6_test_give(7, RULESET6_KIND_MEAT, "meat", 4, 1, &inner) == 0, "second meat");
	close_empty(rs, image);
	expect(ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_WITHDRAW, inner),
	       "second meat is in the living pack");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_WITHDRAW, 0, 0, inner);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "withdraw the second meat");
	expect(ruleset6_test_place(RULESET6_KIND_HALL, "hall", 4, 161, 163, 0, 100, &hall) == 0,
	       "second container");
	close_empty(rs, image);
	expect(!ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_DEPOSIT, inner),
	       "two containers suppress deposit");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, inner);
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "deposit refused while two containers stand");
	expect(ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_PICKUP, bag),
	       "the bag is still a pickup");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_PICKUP, 160, 161, bag);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "pickup of the bag");
	close_empty(rs, image);
	expect(ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_DEPOSIT, bag),
	       "the hall takes the bag");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, bag);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "deposit the bag into the hall");
	expect(ruleset6_test_body(hall, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       inv_n == 1,
	       "hall holds the bag");
	expect(ruleset6_test_unit(160, 163, 17, &born) == 0, "neighbor unit");
	close_empty(rs, image);
	expect(ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_WITHDRAW, bag),
	       "withdraw names the bag in the hall");
	expect(!ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_WITHDRAW, held),
	       "withdraw does not name meat inside the bag");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_WITHDRAW, 0, 0, held);
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "nested meat stays in the bag");
	expect(ruleset6_test_afford_has(PROTO_UNIT_ACTOR_BASE + born, (uint16_t)PROTO_ACTION_WITHDRAW,
				       inner),
	       "a living unit pack is a withdraw source");
	post_action(rs, image, PROTO_UNIT_ACTOR_BASE + born, (uint16_t)PROTO_ACTION_WITHDRAW, 0, 0,
		    inner);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "withdraw from a living unit");
	expect(ruleset6_test_body(born, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       inv_n == 1,
	       "neighbor holds the meat");
}

static const struct proto_map6_publish *map6_publish(const struct proto_map6_chunk *chunk)
{
	const struct proto_map6_tail *tail = map6_tail(chunk);
	const struct proto_map6_pub *pubs = (const struct proto_map6_pub *)(tail + 1);
	const struct proto_map6_result *results =
		(const struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
	const struct proto_map6_cargos *cargos =
		(const struct proto_map6_cargos *)(results + PROTO_MAP6_RESULT_CAP);

	return (const struct proto_map6_publish *)(cargos + 1);
}

/* 1 when an object add, replace, or remove names id. -1 is a bad block. */
static int delta_names(const struct proto_map6_chunk *chunk, uint64_t id, int *removed)
{
	const struct proto_map6_publish *block = map6_publish(chunk);
	uint32_t off = 0;
	uint32_t k;
	int hit = 0;

	if (removed != NULL)
		*removed = 0;
	if (block->kind != (uint32_t)PROTO_PUBLISH_DELTA)
		return -1;
	for (k = 0; k < block->op_count; k++) {
		struct proto_delta_op op;
		uint64_t body = 0;

		if (off > block->op_bytes || sizeof op > block->op_bytes - off)
			return -1;
		memcpy(&op, block->ops + off, sizeof op);
		off += (uint32_t)sizeof op;
		if (op.reserved != 0 || op.nbytes > block->op_bytes - off)
			return -1;
		if ((op.code == (uint16_t)PROTO_DELTA_OBJECT_ADD ||
		     op.code == (uint16_t)PROTO_DELTA_OBJECT_REPLACE ||
		     op.code == (uint16_t)PROTO_DELTA_OBJECT_REMOVE) &&
		    op.nbytes >= sizeof body) {
			memcpy(&body, block->ops + off, sizeof body);
			if (body == id) {
				hit = 1;
				if (removed != NULL &&
				    op.code == (uint16_t)PROTO_DELTA_OBJECT_REMOVE)
					*removed = 1;
			}
		}
		off += op.nbytes;
	}
	if (off != block->op_bytes)
		return -1;
	return hit;
}

/* A carried login and a carried unit are published at the positioned
 * holder. A bag with no cell walks out to whoever holds the bag.
 * The map delta removes the body once and then leaves it alone.
 */
static void test_carried_view(const struct sim_ruleset *rs, void *image)
{
	const struct proto_map6_chunk *chunk;
	const struct proto_map_object *obj;
	uint64_t account = 6;
	uint64_t body;
	uint64_t carrier = 0;
	uint64_t other = 0;
	uint64_t guest = 0;
	uint64_t bag = 0;
	uint64_t meat = 0;
	uint64_t mind;
	int32_t x = 0;
	int32_t y = 0;
	int removed = 0;
	uint16_t code = 0;
	uint64_t target = 1;

	body = PROTO_PLAYER_OBJECT_BASE + account;
	paint(120, 120, 126, 126, PROTO_TERRAIN_PLAINS);
	expect(ruleset6_test_gm(122, 122, account) == 0, "carried player");
	expect(ruleset6_test_unit(122, 123, 23, &carrier) == 0, "carrying unit");
	expect(ruleset6_test_give(account, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0,
	       "meat in the player pack");
	mind = PROTO_UNIT_ACTOR_BASE + carrier;
	close_empty(rs, image);
	expect(ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_PICKUP, body),
	       "the player is a pickup");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_PICKUP, 0, 0, body);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "pickup of the player");
	chunk = image;
	obj = map6_object(chunk, body);
	expect(obj != NULL && obj->x == 122 && obj->y == 123 && obj->actor_id == account &&
		       obj->flags ==
			       ((uint32_t)PROTO_OBJECT_CARRIED | (uint32_t)PROTO_OBJECT_GM),
	       "player view sits on the unit");
	expect(map6_object(chunk, meat) == NULL, "meat is not a view");
	close_empty(rs, image);
	chunk = image;
	expect(delta_names(chunk, body, &removed) == 1 && removed == 1,
	       "pickup removes the player from the map");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_D, 0, 0, 0);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "carrier steps");
	expect(ruleset6_test_at(carrier, &x, &y) == 0 && x == 123 && y == 123, "unit stepped east");
	chunk = image;
	obj = map6_object(chunk, body);
	expect(obj != NULL && obj->x == 123 && obj->y == 123 &&
		       obj->flags ==
			       ((uint32_t)PROTO_OBJECT_CARRIED | (uint32_t)PROTO_OBJECT_GM),
	       "player view follows the unit");
	close_empty(rs, image);
	chunk = image;
	expect(delta_names(chunk, body, &removed) == 0, "the carried player stays off the map");
	expect(ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_DROP, body),
	       "the player is a drop");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_DROP, 122, 122, body);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "drop of the player");
	chunk = image;
	obj = map6_object(chunk, body);
	expect(obj != NULL && obj->x == 122 && obj->y == 122 &&
		       obj->flags == (uint32_t)PROTO_OBJECT_GM,
	       "a dropped player has its own cell");

	close_empty(rs, image);
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_PICKUP, 0, 0, body);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "pickup of the player again");
	expect(ruleset6_test_place(RULESET6_KIND_BAG, NULL, 0, 124, 123, 0, 0, &bag) == 0,
	       "place carried bag");
	close_empty(rs, image);
	expect(ruleset6_test_afford_has(mind, (uint16_t)PROTO_ACTION_DEPOSIT, body),
	       "the bag takes the player");
	post_action(rs, image, mind, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, body);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "deposit of the player");
	chunk = image;
	obj = map6_object(chunk, body);
	expect(obj != NULL && obj->x == 124 && obj->y == 123 &&
		       obj->flags ==
			       ((uint32_t)PROTO_OBJECT_CARRIED | (uint32_t)PROTO_OBJECT_GM),
	       "player view sits on the bag");
	expect(ruleset6_test_unit(124, 124, 24, &other) == 0, "bag carrier");
	close_empty(rs, image);
	expect(ruleset6_test_afford_has(PROTO_UNIT_ACTOR_BASE + other, (uint16_t)PROTO_ACTION_PICKUP,
					bag),
	       "the bag is a pickup");
	post_action(rs, image, PROTO_UNIT_ACTOR_BASE + other, (uint16_t)PROTO_ACTION_PICKUP, 0, 0,
		    bag);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "pickup of the bag");
	chunk = image;
	obj = map6_object(chunk, body);
	expect(obj != NULL && obj->x == 124 && obj->y == 124 &&
		       obj->flags ==
			       ((uint32_t)PROTO_OBJECT_CARRIED | (uint32_t)PROTO_OBJECT_GM),
	       "player view walks out to the bag carrier");
	expect(map6_object(chunk, bag) == NULL, "a mindless bag is not a view");
	expect(map6_object(chunk, meat) == NULL, "nested meat is not a view");

	expect(ruleset6_test_unit(126, 120, 25, &other) == 0, "unit carrier");
	expect(ruleset6_test_unit(126, 121, 26, &guest) == 0, "carried unit");
	close_empty(rs, image);
	expect(ruleset6_test_afford_has(PROTO_UNIT_ACTOR_BASE + other, (uint16_t)PROTO_ACTION_PICKUP,
					guest),
	       "the unit is a pickup");
	post_action(rs, image, PROTO_UNIT_ACTOR_BASE + other, (uint16_t)PROTO_ACTION_PICKUP, 0, 0,
		    guest);
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "pickup of the unit");
	chunk = image;
	obj = map6_object(chunk, guest);
	expect(obj != NULL && obj->x == 126 && obj->y == 120 &&
		       obj->actor_id == PROTO_UNIT_ACTOR_BASE + guest &&
		       obj->flags == (uint32_t)PROTO_OBJECT_CARRIED,
	       "unit view sits on its carrier");
}

static const struct proto_map6_cell *gen_cell(const unsigned char *store, uint32_t x, uint32_t y)
{
	const struct proto_map6_cell *cells =
		(const struct proto_map6_cell *)(store + 64 + sizeof(struct proto_map6_chunk));

	return &cells[y * 200u + x];
}

/* Majority terrain of one 20 by 20 block. A tie keeps the lower id.
 */
static char block_letter(const unsigned char *store, unsigned cx, unsigned cy)
{
	unsigned count[6] = { 0 };
	unsigned by;
	unsigned bx;
	unsigned best = 0;
	unsigned t;

	for (by = 0; by < 20u; by++) {
		for (bx = 0; bx < 20u; bx++) {
			uint32_t id = gen_cell(store, cx * 20u + bx, cy * 20u + by)->terrain_id;

			if (id < 6u)
				count[id]++;
		}
	}
	for (t = 1; t < 6u; t++) {
		if (count[t] > count[best])
			best = t;
	}
	if (best == PROTO_TERRAIN_WATER)
		return 'W';
	if (best == PROTO_TERRAIN_COAST)
		return 'C';
	if (best == PROTO_TERRAIN_PLAINS)
		return 'P';
	if (best == PROTO_TERRAIN_FOREST)
		return 'F';
	if (best == PROTO_TERRAIN_MOUNTAIN)
		return 'M';
	return '?';
}

/* Seed 1, no paint. Terrain is then coast so the loaded-map checks
 * and the open-grid walks still apply.
 */
static int write_fixture(const struct sim_ruleset *rs, const char *path)
{
	unsigned char *buf = NULL;
	size_t n = 0;
	struct proto_map6_cell *cells;
	uint32_t i;
	FILE *fp;

	if (rs->generate(1, 0, NULL, NULL, NULL, NULL, NULL, &buf, &n) != 0 || buf == NULL)
		return -1;
	cells = (struct proto_map6_cell *)(buf + 64 + sizeof(struct proto_map6_chunk));
	for (i = 0; i < 200u * 200u; i++)
		cells[i].terrain_id = (uint32_t)PROTO_TERRAIN_COAST;
	fp = fopen(path, "wb");
	if (fp == NULL) {
		free(buf);
		return -1;
	}
	if (fwrite(buf, 1, n, fp) != n) {
		fclose(fp);
		free(buf);
		return -1;
	}
	fclose(fp);
	free(buf);
	return 0;
}

static void test_cross(const struct sim_ruleset *rs)
{
	unsigned char *a = NULL;
	unsigned char *b = NULL;
	size_t an = 0;
	size_t bn = 0;
	void *ia = NULL;
	void *ib = NULL;
	uint64_t na = 0;
	uint64_t nb = 0;
	uint64_t id = 0;
	struct ruleset6_body body;
	int32_t x = -1;
	int32_t y = -1;
	uint32_t kind = 0;
	uint64_t actor = 0;
	uint64_t agent = 0;
	uint32_t caste = 0;
	uint32_t inv_n = 0;
	int32_t qty = 0;
	int minded = 0;

	expect(rs->generate(1, 0, NULL, NULL, NULL, NULL, NULL, &a, &an) == 0 && a != NULL,
	       "cross gen a");
	expect(rs->generate(2, 1, NULL, NULL, NULL, NULL, NULL, &b, &bn) == 0 && b != NULL,
	       "cross gen b");
	if (a == NULL || b == NULL) {
		free(a);
		free(b);
		return;
	}
	expect(an != bn || memcmp(a, b, an) != 0, "cross buffers differ");
	expect(ruleset6_load_mem(a, an, &ia, &na) == 0 && ia != NULL, "load mem a");
	expect(ruleset6_load_mem(b, bn, &ib, &nb) == 0 && ib != NULL && ib != ia, "load mem b");
	if (ia == NULL || ib == NULL) {
		free(a);
		free(b);
		return;
	}
	ruleset6_use(ia);
	expect(ruleset6_test_unit(10, 10, 9, &id) == 0 && id != 0, "plant on a");
	expect(ruleset6_test_agent_version(id, &agent) == 0 && agent == 0, "fresh unit counter is 0");
	memset(&body, 0, sizeof body);
	expect(ruleset6_detach(ia, id, &body) == 0 && body.object_id == id &&
		       body.agent_version == 0 && body.has_inv == 0,
	       "detach from a");
	expect(ruleset6_test_body(id, &kind, &actor, &caste, &inv_n, &qty, &minded) != 0,
	       "gone from a");
	ruleset6_use(ib);
	expect(ruleset6_test_set_terrain(20, 21, PROTO_TERRAIN_PLAINS) == 0, "dest plains");
	expect(ruleset6_attach(ib, &body, 20, 21) == 0, "attach on b");
	expect(ruleset6_test_at(id, &x, &y) == 0 && x == 20 && y == 21, "present on b");
	expect(ruleset6_test_agent_version(id, &agent) == 0 && agent == 0,
	       "plain attach of a fresh unit installs 0");
	expect(ruleset6_test_body(id, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       kind == RULESET6_KIND_UNIT && caste == 9 && minded == 1 &&
		       actor == PROTO_UNIT_ACTOR_BASE + id,
	       "body kept");
	ruleset6_use(ia);
	expect(ruleset6_test_at(id, &x, &y) != 0, "still gone from a");
	ruleset6_body_release(&body);
	ruleset6_use(ib);
	expect(ruleset6_test_set_agent_version(id, 15) == 0, "store 15");
	memset(&body, 0, sizeof body);
	expect(ruleset6_detach(ib, id, &body) == 0 && body.agent_version == 15, "detach carries 15");
	{
		struct proto_action step;
		uint16_t code = 0;
		uint64_t target = 0;
		uint64_t stamped = 0;
		struct ruleset6_body land;

		memset(&step, 0, sizeof step);
		step.actor_id = body.actor_id;
		step.action_id = (uint16_t)PROTO_ACTION_S;
		step.seq = 7;
		ruleset6_note_crossed(ib, &step);
		expect(ruleset6_test_last_result(&code, &target) == 0 &&
			       code == (uint16_t)PROTO_RESULT_OK,
		       "crossing records ok");
		expect(ruleset6_test_last_agent(&stamped) == 0 && stamped == 16, "crossing stamps 16");
		ruleset6_use(ia);
		expect(ruleset6_test_set_terrain(30, 31, PROTO_TERRAIN_PLAINS) == 0, "source plains");
		expect(ruleset6_attach(ia, &body, 30, 31) == 0, "restore attaches the pre-step body");
		expect(ruleset6_test_agent_version(id, &agent) == 0 && agent == 15,
		       "plain attach installs 15");
		memset(&body, 0, sizeof body);
		expect(ruleset6_detach(ia, id, &body) == 0 && body.agent_version == 15,
		       "detach the restored body");
		land = body;
		land.agent_version = ruleset6_cross_post(&body);
		expect(land.agent_version == 16, "land copy is the post-step counter");
		expect(ruleset6_attach(ib, &land, 20, 21) == 0, "land the post-step counter");
		expect(ruleset6_test_agent_version(id, &agent) == 0 && agent == 16,
		       "destination installs 16");
	}
	ruleset6_body_release(&body);
	expect(ruleset6_test_set_empty_pack(id) == 0, "empty pack on the landed unit");
	memset(&body, 0, sizeof body);
	expect(ruleset6_detach(ib, id, &body) == 0 && body.has_inv == 1 && body.inv_n == 0,
	       "detach keeps an empty pack");
	expect(ruleset6_attach(ia, &body, 30, 31) == 0, "attach the empty pack");
	{
		uint32_t n = 99;

		expect(ruleset6_test_has_pack(id, &n) == 0 && n == 0,
		       "destination keeps the empty pack");
	}
	ruleset6_body_release(&body);
	free(a);
	free(b);
}

/* Auth stays on the actor's world. Apply and restore run on a world
 * that does not hold that actor. Direct apply() stays local.
 */
static void test_issued(const struct sim_ruleset *rs)
{
	unsigned char *a = NULL;
	unsigned char *b = NULL;
	size_t an = 0;
	size_t bn = 0;
	void *ia = NULL;
	void *ib = NULL;
	uint64_t na = 0;
	uint64_t nb = 0;
	uint64_t ida = 0;
	uint64_t idb = 0;

	expect(rs->generate(1, 0, NULL, NULL, NULL, NULL, NULL, &a, &an) == 0 && a != NULL,
	       "issued gen a");
	expect(rs->generate(2, 1, NULL, NULL, NULL, NULL, NULL, &b, &bn) == 0 && b != NULL,
	       "issued gen b");
	if (a == NULL || b == NULL) {
		free(a);
		free(b);
		return;
	}
	expect(ruleset6_load_mem(a, an, &ia, &na) == 0 && ia != NULL, "issued load a");
	expect(ruleset6_load_mem(b, bn, &ib, &nb) == 0 && ib != NULL, "issued load b");
	free(a);
	free(b);
	if (ia == NULL || ib == NULL)
		return;
	ruleset6_use(ia);
	expect(ruleset6_test_place(RULESET6_KIND_HALL, "hall", 4, 1, 1, 0, 100, &ida) == 0 &&
		       ida != 0,
	       "place on the first world");
	ruleset6_use(ib);
	expect(ruleset6_test_place(RULESET6_KIND_HALL, "hall", 4, 1, 1, 0, 100, &idb) == 0 &&
		       idb == ida + 1,
	       "the second world takes the next id");
}

static void test_cell(const struct sim_ruleset *rs)
{
	unsigned char *a = NULL;
	unsigned char *b = NULL;
	size_t an = 0;
	size_t bn = 0;
	void *ia = NULL;
	void *ib = NULL;
	uint64_t na = 0;
	uint64_t nb = 0;
	uint64_t unit = 0;
	uint64_t ground = 0;
	uint64_t meat = 0;
	uint64_t hall = 0;
	uint64_t player = 7;
	struct proto_action slot;
	struct ruleset6_body item;
	struct proto_scan_text scan;
	const struct proto_map_object *obj;
	uint16_t code = 0;
	uint64_t target = 1;
	uint32_t kind = 0;
	uint64_t actor = 0;
	uint32_t caste = 0;
	uint32_t inv_n = 0;
	int32_t qty = 0;
	int minded = 0;
	int32_t x = 0;
	int32_t y = 0;

	expect(rs->generate(1, 0, NULL, NULL, NULL, NULL, NULL, &a, &an) == 0 && a != NULL,
	       "cell gen a");
	expect(rs->generate(2, 1, NULL, NULL, NULL, NULL, NULL, &b, &bn) == 0 && b != NULL,
	       "cell gen b");
	if (a == NULL || b == NULL) {
		free(a);
		free(b);
		return;
	}
	expect(ruleset6_load_mem(a, an, &ia, &na) == 0 && ia != NULL, "cell load a");
	expect(ruleset6_load_mem(b, bn, &ib, &nb) == 0 && ib != NULL && ib != ia, "cell load b");
	if (ia == NULL || ib == NULL) {
		free(a);
		free(b);
		return;
	}

	ruleset6_use(ia);
	expect(ruleset6_test_unit(10, 10, 9, &unit) == 0 && unit != 0, "plant unit");
	memset(&slot, 0, sizeof slot);
	memset(&item, 0, sizeof item);
	slot.actor_id = PROTO_UNIT_ACTOR_BASE + unit;
	slot.action_id = (uint16_t)PROTO_ACTION_SCAN;
	slot.x = 10;
	slot.y = 10;
	expect(ruleset6_cell_auth(ia, &slot, 1, &item) != 0, "unit scan auth");
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "unit scan not afforded");

	expect(ruleset6_test_gm(20, 20, player) == 0, "plant cell gm");
	expect(ruleset6_test_place(RULESET6_KIND_MEAT, "meat", 4, 21, 20, 1, 1, &ground) == 0,
	       "place ground meat");
	memset(&slot, 0, sizeof slot);
	slot.actor_id = player;
	slot.action_id = (uint16_t)PROTO_ACTION_DROP;
	slot.target_id = ground;
	slot.x = 21;
	slot.y = 21;
	expect(ruleset6_cell_auth(ia, &slot, 1, &item) != 0, "uncarried drop auth");
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "uncarried drop refused");
	expect(ruleset6_test_at(ground, &x, &y) == 0 && x == 21 && y == 20, "meat stayed down");

	ruleset6_use(ib);
	expect(ruleset6_test_set_terrain(30, 30, PROTO_TERRAIN_PLAINS) == 0, "create plains");
	expect(ruleset6_test_set_terrain(31, 31, PROTO_TERRAIN_PLAINS) == 0, "scan plains");
	expect(ruleset6_test_set_terrain(40, 40, PROTO_TERRAIN_PLAINS) == 0, "drop plains");
	memset(&slot, 0, sizeof slot);
	slot.actor_id = player;
	slot.action_id = (uint16_t)PROTO_ACTION_CREATE;
	slot.target_id = RULESET6_KIND_HALL;
	slot.x = 30;
	slot.y = 30;
	expect(ruleset6_cell_apply(ib, &slot, NULL) == 0, "create apply");
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "create on the other world");
	obj = designation_at(ib, 30, 30, RULESET6_KIND_HALL);
	expect(obj != NULL, "hall on the other world");

	memset(&slot, 0, sizeof slot);
	slot.actor_id = player;
	slot.action_id = (uint16_t)PROTO_ACTION_MODIFY_TERRAIN;
	slot.target_id = PROTO_TERRAIN_FOREST;
	slot.x = 31;
	slot.y = 31;
	expect(ruleset6_cell_apply(ib, &slot, NULL) == 0, "terrain apply");
	expect(ruleset6_test_last_result(&code, &target) == 0 && code == (uint16_t)PROTO_RESULT_OK,
	       "terrain on the other world");
	memset(&slot, 0, sizeof slot);
	slot.actor_id = player;
	slot.action_id = (uint16_t)PROTO_ACTION_SCAN;
	slot.x = 31;
	slot.y = 31;
	expect(ruleset6_cell_apply(ib, &slot, NULL) == 0, "scan apply");
	memset(&scan, 0, sizeof scan);
	ruleset6_take_scan(&scan);
	expect(scan.nbytes > 0 && scan.nbytes <= PROTO_SCAN_MAX &&
		       strstr((char *)scan.bytes, "terrain 4 forest") != NULL,
	       "scan names the forest");

	expect(ruleset6_test_place(RULESET6_KIND_HALL, "hall", 4, 40, 40, 0, 100, &hall) == 0,
	       "occupy the drop cell");
	expect(ruleset6_test_at(hall, &x, &y) == 0 && x == 40 && y == 40, "hall occupies the cell");
	ruleset6_use(ia);
	expect(ruleset6_test_give(player, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0,
	       "give meat");
	memset(&slot, 0, sizeof slot);
	memset(&item, 0, sizeof item);
	slot.actor_id = player;
	slot.action_id = (uint16_t)PROTO_ACTION_DROP;
	slot.target_id = meat;
	slot.x = 40;
	slot.y = 40;
	expect(ruleset6_cell_auth(ia, &slot, 1, &item) == 0 && item.object_id == meat,
	       "drop auth removes the meat");
	ruleset6_use(ib);
	expect(ruleset6_cell_apply(ib, &slot, &item) == -1, "occupied drop");
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	       "occupied drop refused");
	ruleset6_use(ia);
	expect(ruleset6_cell_restore(ia, player, &item) == 0, "restore meat");
	expect(ruleset6_test_body(PROTO_PLAYER_OBJECT_BASE + player, &kind, &actor, &caste, &inv_n,
				  &qty, &minded) == 0 &&
		       inv_n == 1,
	       "meat is back in the pack");
	expect(ruleset6_test_body(meat, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       kind == RULESET6_KIND_MEAT,
	       "restored meat still exists");
	expect(ruleset6_test_at(meat, &x, &y) != 0, "restored meat has no cell");
	ruleset6_body_release(&item);
	free(a);
	free(b);
}

static uint64_t player_object(uint64_t account)
{
	return PROTO_PLAYER_OBJECT_BASE + account;
}

static int body_missing(uint64_t id)
{
	uint32_t kind = 0;
	uint32_t caste = 0;
	uint32_t inv_n = 0;
	uint64_t actor = 0;
	int32_t qty = 0;
	int minded = 0;

	return ruleset6_test_body(id, &kind, &actor, &caste, &inv_n, &qty, &minded) != 0;
}

static int pack_has(uint64_t holder, uint64_t id)
{
	uint32_t n = 0;
	uint32_t i;

	if (ruleset6_test_has_pack(holder, &n) != 0)
		return 0;
	for (i = 0; i < n; i++) {
		uint64_t got = 0;

		if (ruleset6_test_held(holder, i, &got) == 0 && got == id)
			return 1;
	}
	return 0;
}

static int destroy_accounts(uint32_t begin, uint32_t n, const uint64_t *want)
{
	uint8_t seen[8];
	uint32_t i;

	if (n > 8)
		return 0;
	memset(seen, 0, sizeof seen);
	for (i = 0; i < n; i++) {
		uint16_t action = 0;
		uint16_t code = 0;
		uint64_t target = 0;
		uint32_t k;
		int hit = 0;

		if (ruleset6_test_result(begin + i, &action, &code, &target) != 0)
			return 0;
		if (action != (uint16_t)PROTO_ACTION_DESTROY || code != (uint16_t)PROTO_RESULT_OK)
			return 0;
		for (k = 0; k < n; k++) {
			if (seen[k] || want[k] != target)
				continue;
			seen[k] = 1;
			hit = 1;
			break;
		}
		if (!hit)
			return 0;
	}
	return 1;
}

static int load_two(const struct sim_ruleset *rs, uint64_t seed_a, uint32_t leaf_a, uint64_t seed_b,
		    uint32_t leaf_b, unsigned char **a, unsigned char **b, void **ia, void **ib)
{
	size_t an = 0;
	size_t bn = 0;
	uint64_t na = 0;
	uint64_t nb = 0;

	*a = NULL;
	*b = NULL;
	*ia = NULL;
	*ib = NULL;
	if (rs->generate(seed_a, leaf_a, NULL, NULL, NULL, NULL, NULL, a, &an) != 0 || *a == NULL)
		return -1;
	if (rs->generate(seed_b, leaf_b, NULL, NULL, NULL, NULL, NULL, b, &bn) != 0 || *b == NULL)
		return -1;
	if (ruleset6_load_mem(*a, an, ia, &na) != 0 || *ia == NULL)
		return -1;
	if (ruleset6_load_mem(*b, bn, ib, &nb) != 0 || *ib == NULL)
		return -1;
	return 0;
}

/* Detach and attach keep the pack closure. A neighbor verb uses that
 * same record. A destroy closes every player login in the pack.
 */
static void test_carry(const struct sim_ruleset *rs)
{
	unsigned char *a = NULL;
	unsigned char *b = NULL;
	void *ia = NULL;
	void *ib = NULL;
	struct ruleset6_body body;
	struct proto_action slot;
	uint64_t walker;
	uint64_t meat = 0;
	uint64_t outer = 0;
	uint64_t inner = 0;
	uint64_t passenger;
	uint64_t got = 0;
	uint32_t kind = 0;
	uint32_t caste = 0;
	uint32_t inv_n = 0;
	uint64_t actor = 0;
	int32_t qty = 0;
	int minded = 0;
	int32_t x = 0;
	int32_t y = 0;
	uint32_t n = 0;

	memset(&body, 0, sizeof body);
	expect(load_two(rs, 3, 0, 4, 1, &a, &b, &ia, &ib) == 0, "carry load");
	if (ia == NULL || ib == NULL) {
		ruleset6_body_release(&body);
		free(a);
		free(b);
		return;
	}

	walker = player_object(42);
	ruleset6_use(ia);
	expect(ruleset6_test_gm(10, 10, 42) == 0, "plant the meat walker");
	expect(ruleset6_test_give(42, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0 && meat != 0,
	       "give the walker meat");
	expect(ruleset6_detach(ia, walker, &body) == 0 && body.object_id == walker && body.inv_n == 1,
	       "detach the walker and his meat");
	ruleset6_use(ib);
	expect(ruleset6_test_set_terrain(20, 21, PROTO_TERRAIN_PLAINS) == 0, "meat dest plains");
	expect(ruleset6_attach(ib, &body, 20, 21) == 0, "attach the walker");
	expect(ruleset6_test_held(walker, 0, &got) == 0 && got == meat, "the meat is his only entry");
	expect(ruleset6_test_has_pack(walker, &n) == 0 && n == 1, "one pack entry");
	expect(ruleset6_test_at(meat, &x, &y) != 0, "the meat has no cell");
	ruleset6_use(ia);
	expect(body_missing(walker) && body_missing(meat), "neither id remains on the source");
	ruleset6_body_release(&body);

	walker = player_object(45);
	ruleset6_use(ia);
	expect(ruleset6_test_gm(12, 10, 45) == 0, "plant the nested walker");
	expect(ruleset6_test_tuck(walker, RULESET6_KIND_BAG, "bag", 3, 0, &outer) == 0 && outer != 0,
	       "tuck the outer bag");
	expect(ruleset6_test_tuck(outer, RULESET6_KIND_BAG, "bag", 3, 0, &inner) == 0 && inner != 0,
	       "tuck the inner bag");
	expect(ruleset6_test_tuck(inner, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0 && meat != 0,
	       "tuck the innermost meat");
	memset(&body, 0, sizeof body);
	expect(ruleset6_detach(ia, walker, &body) == 0, "detach the nested bags");
	ruleset6_use(ib);
	expect(ruleset6_test_set_terrain(22, 21, PROTO_TERRAIN_PLAINS) == 0, "nested dest plains");
	expect(ruleset6_attach(ib, &body, 22, 21) == 0, "attach the nested bags");
	expect(ruleset6_test_has_pack(walker, &n) == 0 && n == 1, "outer bag is the only entry");
	expect(ruleset6_test_held(walker, 0, &got) == 0 && got == outer, "the walker holds the outer bag");
	expect(ruleset6_test_has_pack(outer, &n) == 0 && n == 1, "the outer bag holds one id");
	expect(ruleset6_test_held(outer, 0, &got) == 0 && got == inner, "that id is the inner bag");
	expect(ruleset6_test_has_pack(inner, &n) == 0 && n == 1, "the inner bag holds one id");
	expect(ruleset6_test_held(inner, 0, &got) == 0 && got == meat, "that id is the meat");
	ruleset6_body_release(&body);

	walker = player_object(46);
	passenger = player_object(47);
	ruleset6_use(ia);
	expect(ruleset6_test_gm(14, 10, 46) == 0, "plant the carrier");
	expect(ruleset6_test_gm(15, 10, 47) == 0, "plant the passenger");
	expect(ruleset6_test_give(47, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0, "give the passenger meat");
	expect(ruleset6_test_move_into(walker, passenger) == 0, "the carrier picks up the passenger");
	memset(&body, 0, sizeof body);
	expect(ruleset6_detach(ia, walker, &body) == 0, "detach the carrier");
	ruleset6_use(ib);
	expect(ruleset6_test_set_terrain(24, 21, PROTO_TERRAIN_PLAINS) == 0, "carrier dest plains");
	expect(ruleset6_test_set_terrain(25, 21, PROTO_TERRAIN_PLAINS) == 0, "drop cell plains");
	expect(ruleset6_attach(ib, &body, 24, 21) == 0, "attach the carrier");
	expect(ruleset6_test_at(passenger, &x, &y) != 0, "the passenger has no cell");
	expect(ruleset6_test_body(passenger, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       actor == 47 && minded == 1,
	       "the passenger keeps his actor and mind");
	expect(ruleset6_test_held(passenger, 0, &got) == 0 && got == meat, "the passenger still holds the meat");
	close_empty(rs, ib);
	post_action(rs, ib, 46, (uint16_t)PROTO_ACTION_DROP, 25, 21, passenger);
	{
		uint16_t code = 0;
		uint64_t target = 0;

		expect(ruleset6_test_last_result(&code, &target) == 0 &&
			       code == (uint16_t)PROTO_RESULT_OK,
		       "dropping the passenger succeeds");
	}
	expect(ruleset6_test_at(passenger, &x, &y) == 0 && x == 25 && y == 21,
	       "the passenger has a cell");
	expect(ruleset6_test_held(passenger, 0, &got) == 0 && got == meat,
	       "the meat is still his after the drop");
	ruleset6_body_release(&body);

	/* Neighbor verbs. Account 60 stays on the source. */
	{
		struct ruleset6_body item;
		uint64_t actor60 = player_object(60);
		uint64_t who = player_object(61);
		uint64_t bag = 0;
		uint64_t hall = 0;
		uint64_t acct = 0;
		int32_t cell_x = 0;
		int32_t cell_y = 0;
		int32_t undo_qty = -1;
		uint64_t holder = 0;
		uint16_t code = 0;

		memset(&item, 0, sizeof item);
		ruleset6_use(ia);
		expect(ruleset6_test_gm(8, 8, 60) == 0, "plant the neighbor actor");
		ruleset6_use(ib);
		expect(ruleset6_test_set_terrain(12, 12, PROTO_TERRAIN_PLAINS) == 0, "pickup plains");
		expect(ruleset6_test_gm(12, 12, 61) == 0, "plant the foreign player");
		expect(ruleset6_test_give(61, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0,
		       "give the foreign player meat");
		memset(&slot, 0, sizeof slot);
		slot.actor_id = 60;
		slot.action_id = (uint16_t)PROTO_ACTION_PICKUP;
		slot.target_id = who;
		ruleset6_use(ia);
		expect(ruleset6_entity_auth(ia, &slot, 1, &item) == 0, "pickup auth");
		ruleset6_use(ib);
		expect(ruleset6_entity_apply(ib, &slot, &item, &cell_x, &cell_y, &undo_qty, &holder,
					     &code) == 0,
		       "pickup apply");
		ruleset6_use(ia);
		expect(ruleset6_entity_finish(ia, &slot, &item) == 0, "pickup finish");
		expect(ruleset6_test_at(who, &x, &y) != 0, "the picked-up player has no cell");
		expect(ruleset6_test_body(who, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
			       actor == 61 && minded == 1,
		       "pickup keeps the actor and the mind");
		expect(ruleset6_test_account(who, &acct) == 0 && acct == 61, "pickup keeps the account");
		expect(ruleset6_test_held(who, 0, &got) == 0 && got == meat, "pickup keeps his meat");
		expect(pack_has(actor60, who), "he is in the actor pack");
		ruleset6_use(ib);
		expect(body_missing(who) && body_missing(meat), "pickup removed him from the other world");
		ruleset6_body_release(&item);

		memset(&item, 0, sizeof item);
		ruleset6_use(ia);
		expect(ruleset6_test_tuck(actor60, RULESET6_KIND_BAG, "bag", 3, 0, &bag) == 0, "tuck a bag");
		expect(ruleset6_test_tuck(bag, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0,
		       "tuck meat into the bag");
		memset(&slot, 0, sizeof slot);
		slot.actor_id = 60;
		slot.action_id = (uint16_t)PROTO_ACTION_DROP;
		slot.target_id = bag;
		slot.x = 40;
		slot.y = 40;
		expect(ruleset6_cell_auth(ia, &slot, 1, &item) == 0 && item.object_id == bag,
		       "neighbor drop auth");
		ruleset6_use(ib);
		expect(ruleset6_test_set_terrain(40, 40, PROTO_TERRAIN_PLAINS) == 0, "drop plains");
		expect(ruleset6_cell_apply(ib, &slot, &item) == 0, "neighbor drop apply");
		expect(ruleset6_test_at(bag, &x, &y) == 0 && x == 40 && y == 40, "the bag is on that cell");
		expect(ruleset6_test_held(bag, 0, &got) == 0 && got == meat, "the bag still holds the meat");
		ruleset6_body_release(&item);

		memset(&item, 0, sizeof item);
		ruleset6_use(ia);
		expect(ruleset6_test_tuck(actor60, RULESET6_KIND_BAG, "bag", 3, 0, &bag) == 0,
		       "tuck a second bag");
		expect(ruleset6_test_tuck(bag, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0,
		       "tuck meat into the second bag");
		memset(&slot, 0, sizeof slot);
		slot.actor_id = 60;
		slot.action_id = (uint16_t)PROTO_ACTION_DROP;
		slot.target_id = bag;
		slot.x = 41;
		slot.y = 41;
		expect(ruleset6_cell_auth(ia, &slot, 1, &item) == 0, "refused drop auth");
		ruleset6_use(ib);
		expect(ruleset6_test_set_terrain(41, 41, PROTO_TERRAIN_PLAINS) == 0, "occupied plains");
		expect(ruleset6_test_place(RULESET6_KIND_HALL, "hall", 4, 41, 41, 0, 100, &hall) == 0,
		       "occupy the drop cell");
		expect(ruleset6_cell_apply(ib, &slot, &item) == -1, "occupied neighbor drop");
		ruleset6_use(ia);
		expect(ruleset6_cell_restore(ia, 60, &item) == 0, "restore the bag");
		expect(pack_has(actor60, bag), "the bag is back in the pack");
		expect(ruleset6_test_held(bag, 0, &got) == 0 && got == meat, "the restored bag holds the meat");
		ruleset6_body_release(&item);

		memset(&item, 0, sizeof item);
		ruleset6_use(ib);
		expect(ruleset6_test_set_terrain(42, 42, PROTO_TERRAIN_PLAINS) == 0, "hall plains");
		expect(ruleset6_test_place(RULESET6_KIND_HALL, "hall", 4, 42, 42, 0, 100, &hall) == 0,
		       "place the deposit hall");
		ruleset6_use(ia);
		expect(ruleset6_test_tuck(actor60, RULESET6_KIND_BAG, "bag", 3, 0, &bag) == 0,
		       "tuck the deposit bag");
		expect(ruleset6_test_tuck(bag, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0,
		       "tuck meat into the deposit bag");
		memset(&slot, 0, sizeof slot);
		slot.actor_id = 60;
		slot.action_id = (uint16_t)PROTO_ACTION_DEPOSIT;
		slot.target_id = bag;
		expect(ruleset6_entity_auth(ia, &slot, 1, &item) == 0, "deposit auth");
		holder = hall;
		ruleset6_use(ib);
		expect(ruleset6_entity_apply(ib, &slot, &item, &cell_x, &cell_y, &undo_qty, &holder,
					     &code) == 0,
		       "deposit apply");
		ruleset6_use(ia);
		expect(ruleset6_entity_finish(ia, &slot, &item) == 0, "deposit finish");
		ruleset6_use(ib);
		expect(ruleset6_test_held(hall, 0, &got) == 0 && got == bag, "the hall holds the bag");
		expect(ruleset6_test_held(bag, 0, &got) == 0 && got == meat, "the deposited bag holds the meat");
		ruleset6_body_release(&item);
	}

	ruleset6_body_release(&body);
	free(a);
	free(b);

	a = NULL;
	b = NULL;
	ia = NULL;
	ib = NULL;
	expect(load_two(rs, 5, 0, 6, 1, &a, &b, &ia, &ib) == 0, "destroy load");
	if (ia == NULL) {
		free(a);
		free(b);
		return;
	}
	ruleset6_use(ia);
	expect(ruleset6_test_gm(2, 2, 42) == 0, "plant the destroying game master");
	{
		uint64_t bag = 0;
		uint64_t login = player_object(8);
		uint64_t unit = 0;
		uint64_t carrier = player_object(9);
		uint64_t packed = player_object(10);
		uint64_t first = player_object(11);
		uint64_t second = player_object(12);
		uint32_t before = 0;
		uint32_t after = 0;
		uint64_t want_one[1];
		uint64_t want_three[3];

		expect(ruleset6_test_place(RULESET6_KIND_BAG, "bag", 3, 20, 20, 0, 100, &bag) == 0,
		       "place a bag");
		expect(ruleset6_test_gm(22, 22, 8) == 0, "plant the bagged login");
		expect(ruleset6_test_move_into(bag, login) == 0, "move the login into the bag");
		expect(ruleset6_test_result_n(&before) == 0, "count before the bag destroy");
		post_cell(rs, ia, 42, (uint16_t)PROTO_ACTION_DESTROY, 20, 20);
		expect(ruleset6_test_result_n(&after) == 0 && after == before + 1u,
		       "the bag destroy kicks one login");
		want_one[0] = 8;
		expect(destroy_accounts(before, 1, want_one), "that kick names account 8");
		expect(body_missing(bag) && body_missing(login), "the bag and the login are gone");

		expect(ruleset6_test_gm(30, 30, 9) == 0, "plant the unit carrier");
		expect(ruleset6_test_unit(31, 31, 3, &unit) == 0 && unit != 0, "plant a unit");
		expect(ruleset6_test_move_into(carrier, unit) == 0, "move the unit into the pack");
		expect(ruleset6_test_result_n(&before) == 0, "count before the unit destroy");
		post_cell(rs, ia, 42, (uint16_t)PROTO_ACTION_DESTROY, 30, 30);
		expect(ruleset6_test_result_n(&after) == 0 && after == before + 1u,
		       "a carried unit adds no kick");
		want_one[0] = 9;
		expect(destroy_accounts(before, 1, want_one), "only the carrier account is kicked");
		expect(body_missing(carrier) && body_missing(unit), "the carrier and the unit are gone");

		expect(ruleset6_test_gm(40, 40, 10) == 0, "plant the packed login");
		expect(ruleset6_test_tuck(packed, RULESET6_KIND_MEAT, "meat", 4, 1, &meat) == 0,
		       "tuck meat into the packed login");
		expect(ruleset6_test_tuck(packed, RULESET6_KIND_BAG, "bag", 3, 0, &bag) == 0,
		       "tuck a bag into the packed login");
		expect(ruleset6_test_gm(42, 40, 11) == 0, "plant the first carried login");
		expect(ruleset6_test_gm(44, 40, 12) == 0, "plant the second carried login");
		expect(ruleset6_test_move_into(packed, first) == 0, "move the first login in");
		expect(ruleset6_test_move_into(packed, second) == 0, "move the second login in");
		expect(ruleset6_test_result_n(&before) == 0, "count before the pack destroy");
		post_cell(rs, ia, 42, (uint16_t)PROTO_ACTION_DESTROY, 40, 40);
		expect(ruleset6_test_result_n(&after) == 0 && after == before + 3u,
		       "three logins are kicked");
		want_three[0] = 10;
		want_three[1] = 11;
		want_three[2] = 12;
		expect(destroy_accounts(before, 3, want_three), "the kicks name the three accounts");
		expect(body_missing(packed) && body_missing(meat) && body_missing(bag) &&
			       body_missing(first) && body_missing(second),
		       "the pack destroy removes all five");
	}
	free(a);
	free(b);
}

static void test_generate(const struct sim_ruleset *rs)
{
	unsigned char *a = NULL;
	unsigned char *b = NULL;
	unsigned char *c = NULL;
	size_t an = 0;
	size_t bn = 0;
	size_t cn = 0;
	uint8_t paint[100];
	uint8_t north[10];
	uint8_t bad_edge[10];
	static const char seed1[] = "FPFFWPFWWF"
				    "PFPPFFPPWF"
				    "FWWPWFPPPW"
				    "PWFWFPPPWP"
				    "PWWWWPFWFF"
				    "WFFPFWWWPP"
				    "PFPFWWPWFP"
				    "FPFPFWFWPF"
				    "WFFFPWWFFP"
				    "PWFWFWPPWF";
	void *image = NULL;
	uint64_t nbytes = 0;
	uint32_t i;
	FILE *fp;
	const char *path = "/tmp/ruleset6-generate.str";

	expect(rs->generate != NULL, "generate hook");
	expect(rs->generate(9, 0, NULL, NULL, NULL, NULL, NULL, &a, &an) == 0 && a != NULL, "noise");
	memset(north, PROTO_TERRAIN_PLAINS, sizeof north);
	expect(rs->generate(9, 0, NULL, north, NULL, NULL, NULL, &b, &bn) != 0 && b == NULL,
	       "noise border");
	expect(rs->generate(9, 0, NULL, NULL, NULL, NULL, NULL, &b, &bn) == 0, "noise again");
	expect(an == bn && memcmp(a, b, an) == 0, "noise stable");
	memset(paint, 0, sizeof paint);
	expect(rs->generate(9, 0, paint, NULL, NULL, NULL, NULL, &c, &cn) == 0, "empty paint");
	expect(an != cn || memcmp(a, c, an) != 0, "paint is not noise");
	free(a);
	free(b);
	free(c);
	a = NULL;
	paint[0] = 9;
	expect(rs->generate(1, 0, paint, NULL, NULL, NULL, NULL, &a, &an) != 0 && a == NULL,
	       "bad paint");
	memset(paint, PROTO_TERRAIN_PLAINS, sizeof paint);
	expect(rs->generate(3, 1, paint, NULL, NULL, NULL, NULL, &a, &an) == 0, "all plains");
	expect(gen_cell(a, 0, 0)->terrain_id == PROTO_TERRAIN_PLAINS, "plains corner");
	expect(gen_cell(a, 100, 100)->terrain_id == PROTO_TERRAIN_PLAINS ||
		       gen_cell(a, 100, 100)->terrain_id == PROTO_TERRAIN_FOREST,
	       "plains clump");
	free(a);
	a = NULL;
	memset(paint, PROTO_TERRAIN_PLAINS, sizeof paint);
	paint[5 * 10 + 5] = PROTO_TERRAIN_MOUNTAIN;
	expect(rs->generate(3, 0, paint, NULL, NULL, NULL, NULL, &a, &an) == 0, "one mountain");
	expect(gen_cell(a, 5 * 20 + 10, 5 * 20 + 10)->terrain_id == PROTO_TERRAIN_MOUNTAIN,
	       "mountain center");
	expect(gen_cell(a, 5 * 20, 5 * 20)->terrain_id == PROTO_TERRAIN_PLAINS, "mountain rim");
	free(a);
	a = NULL;
	memset(paint, PROTO_TERRAIN_PLAINS, sizeof paint);
	paint[0] = PROTO_TERRAIN_WATER;
	expect(rs->generate(3, 0, paint, NULL, NULL, NULL, NULL, &a, &an) == 0, "shore");
	expect(gen_cell(a, 10, 10)->terrain_id == PROTO_TERRAIN_WATER, "water block");
	expect(gen_cell(a, 19, 10)->terrain_id == PROTO_TERRAIN_COAST, "coast band");
	expect(gen_cell(a, 18, 10)->terrain_id == PROTO_TERRAIN_COAST, "coast inner");
	expect(gen_cell(a, 17, 10)->terrain_id == PROTO_TERRAIN_WATER, "water inside band");
	expect(gen_cell(a, 20, 10)->terrain_id == PROTO_TERRAIN_PLAINS ||
		       gen_cell(a, 20, 10)->terrain_id == PROTO_TERRAIN_FOREST,
	       "land outside water");
	for (i = 0; i < 200u * 200u; i++) {
		const struct proto_map6_cell *cell = gen_cell(a, i % 200u, i / 200u);
		uint32_t x = i % 200u;
		uint32_t y = i / 200u;

		if (cell->terrain_id != PROTO_TERRAIN_MOUNTAIN)
			continue;
		if ((x > 0 && gen_cell(a, x - 1u, y)->terrain_id == PROTO_TERRAIN_WATER) ||
		    (x + 1u < 200u && gen_cell(a, x + 1u, y)->terrain_id == PROTO_TERRAIN_WATER) ||
		    (y > 0 && gen_cell(a, x, y - 1u)->terrain_id == PROTO_TERRAIN_WATER) ||
		    (y + 1u < 200u && gen_cell(a, x, y + 1u)->terrain_id == PROTO_TERRAIN_WATER))
			expect(0, "mountain touches water");
	}
	free(a);
	a = NULL;
	memset(paint, PROTO_TERRAIN_PLAINS, sizeof paint);
	paint[0] = PROTO_TERRAIN_WATER;
	paint[1 * 10 + 1] = PROTO_TERRAIN_WATER;
	expect(rs->generate(3, 0, paint, NULL, NULL, NULL, NULL, &a, &an) == 0, "diagonal water");
	expect(gen_cell(a, 19, 19)->terrain_id == PROTO_TERRAIN_COAST, "corner coast");
	expect(gen_cell(a, 20, 20)->terrain_id == PROTO_TERRAIN_COAST, "other corner coast");
	expect(gen_cell(a, 20, 19)->terrain_id == PROTO_TERRAIN_PLAINS ||
		       gen_cell(a, 20, 19)->terrain_id == PROTO_TERRAIN_FOREST,
	       "land between corners");
	expect(gen_cell(a, 19, 20)->terrain_id == PROTO_TERRAIN_PLAINS ||
		       gen_cell(a, 19, 20)->terrain_id == PROTO_TERRAIN_FOREST,
	       "other land between corners");
	free(a);
	a = NULL;
	memset(paint, PROTO_TERRAIN_WATER, sizeof paint);
	memset(north, PROTO_TERRAIN_PLAINS, sizeof north);
	expect(rs->generate(3, 0, paint, north, NULL, NULL, NULL, &a, &an) == 0, "north land");
	expect(gen_cell(a, 10, 199)->terrain_id == PROTO_TERRAIN_COAST, "outside coast");
	expect(gen_cell(a, 10, 198)->terrain_id == PROTO_TERRAIN_COAST, "outside coast inner");
	expect(gen_cell(a, 10, 197)->terrain_id == PROTO_TERRAIN_WATER, "inside the band");
	expect(gen_cell(a, 10, 199)->terrain_id != PROTO_TERRAIN_PLAINS, "border not written");
	free(a);
	a = NULL;
	memset(north, PROTO_TERRAIN_WATER, sizeof north);
	expect(rs->generate(3, 0, paint, north, NULL, NULL, NULL, &a, &an) == 0, "north water");
	expect(gen_cell(a, 10, 199)->terrain_id == PROTO_TERRAIN_WATER, "water meets water");
	free(a);
	a = NULL;
	memset(paint, PROTO_TERRAIN_PLAINS, sizeof paint);
	memset(bad_edge, PROTO_TERRAIN_PLAINS, sizeof bad_edge);
	bad_edge[3] = 0;
	expect(rs->generate(3, 0, paint, bad_edge, NULL, NULL, NULL, &b, &bn) != 0 && b == NULL,
	       "bad edge");
	bad_edge[3] = 9;
	expect(rs->generate(3, 0, paint, bad_edge, NULL, NULL, NULL, &b, &bn) != 0 && b == NULL,
	       "bad edge byte");
	expect(rs->generate(3, 0, paint, NULL, NULL, NULL, NULL, &a, &an) == 0, "file leaf");
	memset(paint, 0, sizeof paint);
	expect(rs->generate(1, 0, paint, NULL, NULL, NULL, NULL, &c, &cn) == 0 && c != NULL,
	       "seed 1");
	if (c != NULL) {
		unsigned cy;
		unsigned cx;

		for (cy = 0; cy < 10u; cy++) {
			for (cx = 0; cx < 10u; cx++) {
				if (block_letter(c, cx, cy) != seed1[cy * 10u + cx])
					expect(0, "seed 1 block");
			}
		}
		free(c);
		c = NULL;
	}
	fp = fopen(path, "wb");
	expect(fp != NULL, "gen file");
	if (fp != NULL) {
		expect(fwrite(a, 1, an, fp) == an, "gen write");
		fclose(fp);
		expect(rs->load(path, &image, &nbytes) == 0 && image != NULL, "gen load");
		if (image != NULL) {
			const struct proto_map6_chunk *chunk = image;

			expect(chunk->cell_count == 40000u, "gen cells");
			expect(chunk->world_gen == 3u, "gen seed");
			free(image);
		}
	}
	free(a);
}

/* count is north, east, south, west. A hall has no actor. */
static void test_face(const struct sim_ruleset *rs)
{
	unsigned char *bytes = NULL;
	size_t n = 0;
	void *image = NULL;
	uint64_t nbytes = 0;
	uint64_t id = 0;
	uint32_t count[4];

	expect(rs->generate(3, 2, NULL, NULL, NULL, NULL, NULL, &bytes, &n) == 0 && bytes != NULL,
	       "face gen");
	if (bytes == NULL)
		return;
	expect(ruleset6_load_mem(bytes, n, &image, &nbytes) == 0 && image != NULL, "face load");
	free(bytes);
	if (image == NULL)
		return;
	ruleset6_use(image);
	ruleset6_face_actors(image, count);
	expect(count[0] == 0 && count[1] == 0 && count[2] == 0 && count[3] == 0, "empty rims");
	expect(ruleset6_test_unit(0, 5, 1, &id) == 0 && id != 0, "west rim unit");
	ruleset6_face_actors(image, count);
	expect(count[0] == 0 && count[1] == 0 && count[2] == 0 && count[3] == 1, "west rim is one");
	expect(ruleset6_test_unit(0, 0, 1, &id) == 0 && id != 0, "corner unit");
	ruleset6_face_actors(image, count);
	expect(count[0] == 0 && count[1] == 0 && count[2] == 1 && count[3] == 2,
	       "corner counts west and south");
	expect(ruleset6_test_unit(3, 3, 1, &id) == 0 && id != 0, "interior unit");
	ruleset6_face_actors(image, count);
	expect(count[0] == 0 && count[1] == 0 && count[2] == 1 && count[3] == 2,
	       "interior adds nothing");
	expect(ruleset6_test_place(RULESET6_KIND_HALL, "hall", 4, 0, 8, 0, 100, &id) == 0 && id != 0,
	       "west hall");
	ruleset6_face_actors(image, count);
	expect(count[0] == 0 && count[1] == 0 && count[2] == 1 && count[3] == 2,
	       "a hall is not an actor");
}

/* An expiry at the open tick records the request tick, the expiry,
 * and that same open tick. A later packet behind the body's agent
 * counter records stale. Both stay capability rejects at rank 7.
 */
static void test_cap_reject(const struct sim_ruleset *rs, void *image)
{
	struct sim_event ev;
	struct proto_action slot;
	char text[512];
	char tick_text[32];
	char expiry_text[32];
	uint64_t tick = 0;
	uint64_t world = 0;
	uint64_t unit = 0;
	uint64_t actor = 0;
	uint32_t kind = 0;
	uint32_t caste = 0;
	uint32_t inv_n = 0;
	int32_t qty = 0;
	int minded = 0;
	uint16_t code = 0;
	uint64_t target = 0;

	(void)rs;
	expect(ruleset6_test_unit(190, 190, 1, &unit) == 0 && unit != 0, "reject unit");
	expect(ruleset6_test_body(unit, &kind, &actor, &caste, &inv_n, &qty, &minded) == 0 &&
		       actor != 0,
	       "reject actor");
	close_empty(rs, image);
	expect(ruleset6_test_clock(&tick, &world) == 0, "reject clock");
	expect(ruleset6_test_events_clear() == 0, "clear before expiry");
	expect(cap_packet(text, sizeof text, tick, tick, world, 1, actor, "harvest", 1,
			  "expire-token") > 0,
	       "expiry text");
	memset(&slot, 0, sizeof slot);
	slot.actor_id = actor;
	slot.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
	slot.seq = 1;
	ruleset6_apply_capability(image, &slot, (const uint8_t *)text, (uint32_t)strlen(text));
	expect(count_kind((uint16_t)SIM_EVENT_COMMAND_REJECTED) == 1, "one expiry row");
	expect(take_kind((uint16_t)SIM_EVENT_COMMAND_REJECTED, 0, &ev) == 0, "expiry row");
	snprintf(tick_text, sizeof tick_text, "%llu", (unsigned long long)tick);
	expect(ev.have_action && ev.action_id == (uint16_t)PROTO_ACTION_CAPABILITY, "expiry action");
	expect(ev.have_detail && strcmp(ev.detail, "expired") == 0, "expiry word");
	expect(ev.have_old && strcmp(ev.old_value, tick_text) == 0, "expiry request tick");
	expect(ev.have_new && strcmp(ev.new_value, tick_text) == 0, "expiry horizon");
	expect(ev.sim_tick == tick, "expiry live tick");
	expect(ev.have_actor && ev.actor_id == actor, "expiry actor");
	expect(ev.have_target && ev.target_id == 1, "expiry target");
	expect(sim_event_rank(&ev) == 7, "expiry rank");
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_VIEW_REJECT_EXPIRED,
	       "expiry result");

	expect(ruleset6_test_set_agent_version(unit, 5) == 0, "raise agent");
	expect(ruleset6_test_events_clear() == 0, "clear before stale");
	expect(cap_packet(text, sizeof text, tick, tick + 8u, world, 4, actor, "harvest", 1,
			  "stale-token") > 0,
	       "stale text");
	snprintf(expiry_text, sizeof expiry_text, "%llu", (unsigned long long)(tick + 8u));
	ruleset6_apply_capability(image, &slot, (const uint8_t *)text, (uint32_t)strlen(text));
	expect(count_kind((uint16_t)SIM_EVENT_COMMAND_REJECTED) == 1, "one stale row");
	expect(take_kind((uint16_t)SIM_EVENT_COMMAND_REJECTED, 0, &ev) == 0, "stale row");
	expect(ev.have_action && ev.action_id == (uint16_t)PROTO_ACTION_CAPABILITY, "stale action");
	expect(ev.have_detail && strcmp(ev.detail, "stale") == 0, "stale word");
	expect(ev.have_old && strcmp(ev.old_value, tick_text) == 0, "stale request tick");
	expect(ev.have_new && strcmp(ev.new_value, expiry_text) == 0, "stale horizon");
	expect(ev.sim_tick == tick, "stale live tick");
	expect(sim_event_rank(&ev) == 7, "stale rank");
	expect(ruleset6_test_last_result(&code, &target) == 0 &&
		       code == (uint16_t)PROTO_VIEW_REJECT_STALE,
	       "stale result");
}

int main(void)
{
	const char *path = "/tmp/ruleset6-fixture.str";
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

	if (rs == NULL || rs->load == NULL || rs->apply == NULL || rs->save == NULL ||
	    rs->generate == NULL) {
		fprintf(stderr, "fail: export\n");
		return 1;
	}
	if (write_fixture(rs, path) != 0) {
		fprintf(stderr, "fail: fixture\n");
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
	test_keep_right();
	test_room(rs, image);
	test_same_tick(rs, image);
	test_lives(rs, image);
	test_history(rs, image);
	test_cargo(rs, image);
	test_shapes(rs, image);
	test_carried_view(rs, image);
	test_cap_reject(rs, image);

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
	test_generate(rs);
	test_cross(rs);
	test_issued(rs);
	test_cell(rs);
	test_carry(rs);
	test_face(rs);
	if (fails != 0) {
		fprintf(stderr, "%d failed\n", fails);
		return 1;
	}
	printf("ruleset6_test ok\n");
	return 0;
}
