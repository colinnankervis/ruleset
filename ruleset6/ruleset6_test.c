/* Load the prepared STR6, check the 9 by 9, and stamp a watermark. */
#include "rulesets/ruleset6.h"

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
	for (i = 0; i < chunk->object_count && i < PROTO_MAP5_OBJECT_CAP; i++) {
		if (objects[i].object_id == object_id)
			return &objects[i];
	}
	return NULL;
}

static const struct proto_map5_tail *map6_tail(const struct proto_map6_chunk *chunk)
{
	const unsigned char *base = (const unsigned char *)chunk;
	size_t off;

	off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
	      (size_t)PROTO_MAP5_OBJECT_CAP * sizeof(struct proto_map_object);
	return (const struct proto_map5_tail *)(base + off);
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

/* A hall with room publishes the bit. A full quantity, eight items,
 * and a deer do not. Claim restamps that caste and publishes nothing.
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
	expect(obj != NULL && obj->flags == 0, "full hall bit");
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
