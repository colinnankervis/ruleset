/* Load the prepared STR6, check the 9 by 9, and stamp a watermark. */
#include "rulesets/ruleset6.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int ruleset6_test_set_terrain(int32_t x, int32_t y, uint32_t terrain);

static int fails;

static void expect(int cond, const char *what)
{
	if (cond)
		return;
	fprintf(stderr, "fail: %s\n", what);
	fails++;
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
