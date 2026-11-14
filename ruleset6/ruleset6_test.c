/* Load the prepared STR6, check the 9 by 9, and stamp a watermark. */
#include "rulesets/ruleset6.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int ruleset6_test_set_terrain(int32_t x, int32_t y, uint32_t terrain);
int ruleset6_test_place(uint32_t kind, const char *name, uint16_t name_len, int32_t x, int32_t y,
			int32_t qty, int32_t cap, uint64_t *out_id);
int ruleset6_test_toward(uint64_t self_id, int32_t tx, int32_t ty, uint16_t *action);
int ruleset6_test_shift(uint64_t self_id, uint16_t action);
int ruleset6_test_at(uint64_t self_id, int32_t *x, int32_t *y);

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
