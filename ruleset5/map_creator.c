/* Write one ruleset5 STR5 store. Edit the defines below and
 * rebuild. The only argument is --seed. The same seed and the
 * same defines write the same bytes. This program is not linked
 * into the daemons.
 *
 * usage: map_creator --seed <uint64>
 */

#include "map/map.h"
#include "rulesets/ruleset5.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NUM_HALLS 1
#define NUM_DEER 1
#define AGENT_ID 1

#define HALL1_QTY 0
#define HALL1_CAP 8
#define HALL2_QTY 0
#define HALL2_CAP 8
#define HALL3_QTY 0
#define HALL3_CAP 8

#define DEER1_QTY 5
#define DEER2_QTY 0
#define DEER3_QTY 1
#define DEER4_QTY 1
#define DEER5_QTY 1

#define SIDE 10
#define WALK_NEED 90

_Static_assert(NUM_HALLS >= 1 && NUM_HALLS <= 3, "NUM_HALLS is 1..3");
_Static_assert(NUM_DEER >= 1 && NUM_DEER <= 5, "NUM_DEER is 1..5");
_Static_assert(AGENT_ID >= 1 && (unsigned long long)AGENT_ID < (1ull << 31),
	       "AGENT_ID");
_Static_assert(HALL1_CAP >= 1 && HALL1_QTY >= 0 && HALL1_QTY <= HALL1_CAP, "hall 1");
_Static_assert(HALL2_CAP >= 1 && HALL2_QTY >= 0 && HALL2_QTY <= HALL2_CAP, "hall 2");
_Static_assert(HALL3_CAP >= 1 && HALL3_QTY >= 0 && HALL3_QTY <= HALL3_CAP, "hall 3");
_Static_assert(DEER1_QTY >= 0, "deer 1");
_Static_assert(DEER2_QTY >= 0, "deer 2");
_Static_assert(DEER3_QTY >= 0, "deer 3");
_Static_assert(DEER4_QTY >= 0, "deer 4");
_Static_assert(DEER5_QTY >= 0, "deer 5");
_Static_assert(sizeof(struct proto_store5_hdr) == 16u, "store header");
_Static_assert(sizeof(struct proto_store5_section) == 24u, "store section");
_Static_assert(sizeof(struct proto_map5_chunk) == 32u, "map5 header");
_Static_assert(sizeof(struct proto_map5_cell) == 16u, "map5 cell");
_Static_assert(sizeof(struct proto_obj5_chunk) == 24u, "obj5 header");
_Static_assert(sizeof(struct proto_comp_hdr) == 4u, "comp header");
_Static_assert(sizeof(struct proto_comp_vitals) == 4u, "vitals");
_Static_assert(sizeof(struct proto_comp_identity) == 56u, "identity");

static const int32_t hall_qty[3] = {HALL1_QTY, HALL2_QTY, HALL3_QTY};
static const int32_t hall_cap[3] = {HALL1_CAP, HALL2_CAP, HALL3_CAP};
static const int32_t deer_qty[5] = {DEER1_QTY, DEER2_QTY, DEER3_QTY, DEER4_QTY, DEER5_QTY};
static const int step_x[4] = {-1, 1, 0, 0};
static const int step_y[4] = {0, 0, -1, 1};

static uint64_t rng_state;

static void usage(void)
{
	fprintf(stderr, "usage: map_creator --seed <uint64>\n");
}

static int parse_u64(const char *s, uint64_t *out)
{
	uint64_t v = 0;
	size_t i;

	if (s == NULL || s[0] == '\0')
		return -1;
	for (i = 0; s[i] != '\0'; i++) {
		unsigned d;

		if (s[i] < '0' || s[i] > '9')
			return -1;
		d = (unsigned)(s[i] - '0');
		if (v > UINT64_MAX / 10ull ||
		    (v == UINT64_MAX / 10ull && (uint64_t)d > UINT64_MAX % 10ull))
			return -1;
		v = v * 10ull + (uint64_t)d;
	}
	*out = v;
	return 0;
}

static uint64_t rng_next(void)
{
	uint64_t z = (rng_state += 0x9E3779B97F4A7C15ull);

	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	return z ^ (z >> 31);
}

static int is_walkable(uint32_t terrain)
{
	return terrain == PROTO_TERRAIN_COAST || terrain == PROTO_TERRAIN_PLAINS ||
	       terrain == PROTO_TERRAIN_FOREST;
}

static int chebyshev(int ay, int ax, int by, int bx)
{
	int dy = ay > by ? ay - by : by - ay;
	int dx = ax > bx ? ax - bx : bx - ax;

	return dy > dx ? dy : dx;
}

static int on_board(int y, int x)
{
	return y >= 0 && x >= 0 && y < SIDE && x < SIDE;
}

static void flood(const uint32_t terrain[SIDE][SIDE], int label[SIDE][SIDE], int y, int x,
		  int id)
{
	int sy[SIDE * SIDE];
	int sx[SIDE * SIDE];
	int n = 1;

	sy[0] = y;
	sx[0] = x;
	label[y][x] = id;
	while (n > 0) {
		int cy;
		int cx;
		int k;

		n--;
		cy = sy[n];
		cx = sx[n];
		for (k = 0; k < 4; k++) {
			int ny = cy + step_y[k];
			int nx = cx + step_x[k];

			if (!on_board(ny, nx) || label[ny][nx] != 0 ||
			    !is_walkable(terrain[ny][nx]))
				continue;
			if (n >= SIDE * SIDE)
				return;
			label[ny][nx] = id;
			sy[n] = ny;
			sx[n] = nx;
			n++;
		}
	}
}

static void mark_components(const uint32_t terrain[SIDE][SIDE], int label[SIDE][SIDE],
			    int *ncomp, int *main_id)
{
	int y;
	int x;
	int id = 0;
	int low_y = SIDE;
	int low_x = SIDE;

	memset(label, 0, (size_t)SIDE * (size_t)SIDE * sizeof label[0][0]);
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			if (!is_walkable(terrain[y][x]) || label[y][x] != 0)
				continue;
			id++;
			flood(terrain, label, y, x, id);
		}
	}
	*ncomp = id;
	*main_id = 0;
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			if (!is_walkable(terrain[y][x]))
				continue;
			if (y < low_y || (y == low_y && x < low_x)) {
				low_y = y;
				low_x = x;
				*main_id = label[y][x];
			}
		}
	}
}

static int path_push(const int parent[SIDE * SIDE], int cell, int *out, int cap)
{
	int n = 0;

	while (cell >= 0 && n < cap) {
		out[n++] = cell;
		cell = parent[cell];
	}
	return n;
}

/* 1 when the path source..v through via_new is lexicographically
 * smaller than the path through via_old. Both end on v.
 */
static int path_smaller(const int parent[SIDE * SIDE], int via_new, int via_old, int v)
{
	int anew[SIDE * SIDE];
	int aold[SIDE * SIDE];
	int tail_new[SIDE * SIDE];
	int tail_old[SIDE * SIDE];
	int nnew;
	int nold;
	int i;

	nnew = path_push(parent, via_new, tail_new, SIDE * SIDE);
	nold = path_push(parent, via_old, tail_old, SIDE * SIDE);
	if (nnew + 1 > SIDE * SIDE || nold + 1 > SIDE * SIDE)
		return 0;
	anew[0] = v;
	aold[0] = v;
	memcpy(anew + 1, tail_new, (size_t)nnew * sizeof anew[0]);
	memcpy(aold + 1, tail_old, (size_t)nold * sizeof aold[0]);
	nnew++;
	nold++;
	if (nnew != nold)
		return nnew < nold;
	for (i = nnew - 1; i >= 0; i--) {
		int ay = anew[i] / SIDE;
		int ax = anew[i] % SIDE;
		int by = aold[i] / SIDE;
		int bx = aold[i] % SIDE;

		if (ay != by)
			return ay < by;
		if (ax != bx)
			return ax < bx;
	}
	return 0;
}

/* 1 when the path from the source to a is lexicographically smaller
 * than the path to b. path_push stores the cell first and the source last.
 */
static int full_path_smaller(const int parent[SIDE * SIDE], int a, int b)
{
	int pa[SIDE * SIDE];
	int pb[SIDE * SIDE];
	int na = path_push(parent, a, pa, SIDE * SIDE);
	int nb = path_push(parent, b, pb, SIDE * SIDE);
	int n = na < nb ? na : nb;
	int k;

	for (k = 1; k <= n; k++) {
		int ay = pa[na - k] / SIDE;
		int ax = pa[na - k] % SIDE;
		int by = pb[nb - k] / SIDE;
		int bx = pb[nb - k] % SIDE;

		if (ay != by)
			return ay < by;
		if (ax != bx)
			return ax < bx;
	}
	return na < nb;
}

static int carve(uint32_t terrain[SIDE][SIDE], int sy, int sx, const int label[SIDE][SIDE],
		 int main_id)
{
	int dist[SIDE * SIDE];
	int parent[SIDE * SIDE];
	int frontier[SIDE * SIDE];
	int nf = 1;
	int i;
	int best = -1;
	int best_dist = 0;
	int changed = 0;
	int path[SIDE * SIDE];
	int npath;

	for (i = 0; i < SIDE * SIDE; i++) {
		dist[i] = -1;
		parent[i] = -1;
	}
	frontier[0] = sy * SIDE + sx;
	dist[frontier[0]] = 0;
	while (nf > 0) {
		int next[SIDE * SIDE];
		int nn = 0;
		int f;
		int hit = 0;

		for (f = 0; f < nf; f++) {
			int u = frontier[f];
			int uy = u / SIDE;
			int ux = u % SIDE;
			int k;

			for (k = 0; k < 4; k++) {
				int ny = uy + step_y[k];
				int nx = ux + step_x[k];
				int v;
				int nd;

				if (!on_board(ny, nx))
					continue;
				v = ny * SIDE + nx;
				nd = dist[u] + 1;
				if (dist[v] < 0) {
					dist[v] = nd;
					parent[v] = u;
					if (nn < SIDE * SIDE)
						next[nn++] = v;
				} else if (dist[v] == nd &&
					   path_smaller(parent, u, parent[v], v)) {
					parent[v] = u;
				}
			}
		}
		for (f = 0; f < nn; f++) {
			int y = next[f] / SIDE;
			int x = next[f] % SIDE;

			if (label[y][x] == main_id)
				hit = 1;
			frontier[f] = next[f];
		}
		nf = nn;
		if (hit)
			break;
	}
	for (i = 0; i < SIDE * SIDE; i++) {
		int y = i / SIDE;
		int x = i % SIDE;

		if (label[y][x] != main_id || dist[i] < 0)
			continue;
		if (best < 0 || dist[i] < best_dist ||
		    (dist[i] == best_dist && full_path_smaller(parent, i, best))) {
			best = i;
			best_dist = dist[i];
		}
	}
	if (best < 0)
		return -1;
	npath = path_push(parent, best, path, SIDE * SIDE);
	for (i = 0; i < npath; i++) {
		int y = path[i] / SIDE;
		int x = path[i] % SIDE;

		if (is_walkable(terrain[y][x]))
			continue;
		terrain[y][x] = PROTO_TERRAIN_PLAINS;
		changed = 1;
	}
	return changed ? 0 : -1;
}

static int repair_terrain(uint32_t terrain[SIDE][SIDE])
{
	int guard;

	for (;;) {
		int n = 0;
		int y;
		int x;
		int opened = 0;

		for (y = 0; y < SIDE; y++) {
			for (x = 0; x < SIDE; x++) {
				if (is_walkable(terrain[y][x]))
					n++;
			}
		}
		if (n >= WALK_NEED)
			break;
		for (y = 0; y < SIDE && !opened; y++) {
			for (x = 0; x < SIDE; x++) {
				if (is_walkable(terrain[y][x]))
					continue;
				terrain[y][x] = PROTO_TERRAIN_PLAINS;
				opened = 1;
				break;
			}
		}
		if (!opened)
			return -1;
	}
	for (guard = 0; guard < SIDE * SIDE; guard++) {
		int label[SIDE][SIDE];
		int ncomp = 0;
		int main_id = 0;
		int y;
		int x;
		int ey = -1;
		int ex = -1;

		mark_components(terrain, label, &ncomp, &main_id);
		if (ncomp <= 1)
			return 0;
		for (y = 0; y < SIDE && ey < 0; y++) {
			for (x = 0; x < SIDE; x++) {
				if (label[y][x] == 0 || label[y][x] == main_id)
					continue;
				ey = y;
				ex = x;
				break;
			}
		}
		if (ey < 0 || carve(terrain, ey, ex, label, main_id) != 0)
			return -1;
	}
	return -1;
}

/* The grid is 10 by 10, so water and mountain stay rare.
 * One roll in 32 is water and one is mountain. Rolls 2 through
 * 5 are coast, 6 through 11 are forest, and the rest are plains.
 * Repair opens blocked cells until WALK_NEED of them are walkable.
 */
static void fill_terrain(uint32_t terrain[SIDE][SIDE])
{
	int y;
	int x;

	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			uint64_t roll = rng_next() % 32ull;

			if (roll == 0)
				terrain[y][x] = PROTO_TERRAIN_WATER;
			else if (roll == 1)
				terrain[y][x] = PROTO_TERRAIN_MOUNTAIN;
			else if (roll <= 5)
				terrain[y][x] = PROTO_TERRAIN_COAST;
			else if (roll <= 11)
				terrain[y][x] = PROTO_TERRAIN_FOREST;
			else
				terrain[y][x] = PROTO_TERRAIN_PLAINS;
		}
	}
}

struct spot {
	int y;
	int x;
};

static int pick_spot(const struct spot *cands, int n, struct spot *out)
{
	uint64_t r;

	if (n <= 0)
		return -1;
	r = rng_next() % (uint64_t)n;
	*out = cands[r];
	return 0;
}

static int place_bodies(const uint32_t terrain[SIDE][SIDE], struct spot *halls, struct spot *deer,
			struct spot *agent)
{
	int occ[SIDE][SIDE];
	struct spot cands[SIDE * SIDE];
	int n;
	int i;
	int y;
	int x;
	int radius;

	memset(occ, 0, sizeof occ);
	n = 0;
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			if (!is_walkable(terrain[y][x]))
				continue;
			cands[n].y = y;
			cands[n].x = x;
			n++;
		}
	}
	if (pick_spot(cands, n, &halls[0]) != 0) {
		fprintf(stderr, "map_creator: cannot place hall\n");
		return -1;
	}
	occ[halls[0].y][halls[0].x] = 1;
	for (i = 1; i < NUM_HALLS; i++) {
		int placed = 0;

		for (radius = 3; radius <= (SIDE - 1) * 2 && !placed; radius++) {
			n = 0;
			for (y = 0; y < SIDE; y++) {
				for (x = 0; x < SIDE; x++) {
					int h;
					int near = 0;

					if (!is_walkable(terrain[y][x]) || occ[y][x])
						continue;
					for (h = 0; h < i; h++) {
						if (chebyshev(y, x, halls[h].y, halls[h].x) <=
						    radius)
							near = 1;
					}
					if (!near)
						continue;
					cands[n].y = y;
					cands[n].x = x;
					n++;
				}
			}
			if (n == 0)
				continue;
			if (pick_spot(cands, n, &halls[i]) != 0) {
				fprintf(stderr, "map_creator: cannot place hall\n");
				return -1;
			}
			occ[halls[i].y][halls[i].x] = 1;
			placed = 1;
		}
		if (!placed) {
			fprintf(stderr, "map_creator: cannot place hall\n");
			return -1;
		}
	}
	n = 0;
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			int h;
			int near = 0;

			if (!is_walkable(terrain[y][x]) || occ[y][x])
				continue;
			for (h = 0; h < NUM_HALLS; h++) {
				if (chebyshev(y, x, halls[h].y, halls[h].x) == 1)
					near = 1;
			}
			if (!near)
				continue;
			cands[n].y = y;
			cands[n].x = x;
			n++;
		}
	}
	if (pick_spot(cands, n, agent) != 0) {
		fprintf(stderr, "map_creator: cannot place agent\n");
		return -1;
	}
	occ[agent->y][agent->x] = 1;
	for (i = 0; i < NUM_DEER; i++) {
		unsigned char reach[SIDE][SIDE];
		int qy[SIDE * SIDE];
		int qx[SIDE * SIDE];
		int qh = 0;
		int qt = 1;

		memset(reach, 0, sizeof reach);
		qy[0] = agent->y;
		qx[0] = agent->x;
		reach[agent->y][agent->x] = 1;
		while (qh < qt) {
			int cy = qy[qh];
			int cx = qx[qh];
			int k;

			qh++;
			for (k = 0; k < 4; k++) {
				int ny = cy + step_y[k];
				int nx = cx + step_x[k];

				if (!on_board(ny, nx) || reach[ny][nx] ||
				    !is_walkable(terrain[ny][nx]))
					continue;
				reach[ny][nx] = 1;
				qy[qt] = ny;
				qx[qt] = nx;
				qt++;
			}
		}
		n = 0;
		for (y = 0; y < SIDE; y++) {
			for (x = 0; x < SIDE; x++) {
				if (!is_walkable(terrain[y][x]) || occ[y][x] || !reach[y][x])
					continue;
				cands[n].y = y;
				cands[n].x = x;
				n++;
			}
		}
		if (pick_spot(cands, n, &deer[i]) != 0) {
			fprintf(stderr, "map_creator: cannot place deer\n");
			return -1;
		}
		occ[deer[i].y][deer[i].x] = 1;
	}
	return 0;
}

struct bytebuf {
	unsigned char *p;
	size_t n;
	size_t cap;
};

static int bb_add(struct bytebuf *b, const void *src, size_t n)
{
	size_t cap;
	unsigned char *grown;

	if (n > SIZE_MAX - b->n)
		return -1;
	if (b->n + n > b->cap) {
		cap = b->cap == 0 ? 256u : b->cap;
		while (cap < b->n + n) {
			if (cap > SIZE_MAX / 2u)
				return -1;
			cap *= 2u;
		}
		grown = realloc(b->p, cap);
		if (grown == NULL)
			return -1;
		b->p = grown;
		b->cap = cap;
	}
	if (n != 0)
		memcpy(b->p + b->n, src, n);
	b->n += n;
	return 0;
}

static int emit_comp(struct bytebuf *b, uint16_t type, const void *payload, uint16_t sz)
{
	struct proto_comp_hdr hdr;

	hdr.type = type;
	hdr.size = sz;
	if (bb_add(b, &hdr, sizeof hdr) != 0)
		return -1;
	return bb_add(b, payload, sz);
}

static int emit_prefix(struct bytebuf *b, uint64_t id, uint16_t comps)
{
	unsigned char prefix[PROTO_OBJ5_ENTITY_BYTES];
	uint16_t zero = 0;

	memset(prefix, 0, sizeof prefix);
	memcpy(prefix, &id, sizeof id);
	memcpy(prefix + 8, &comps, sizeof comps);
	memcpy(prefix + 10, &zero, sizeof zero);
	return bb_add(b, prefix, sizeof prefix);
}

static int emit_pos_kind(struct bytebuf *b, int y, int x, uint32_t kind)
{
	int32_t xy[2];

	xy[0] = x;
	xy[1] = y;
	if (emit_comp(b, (uint16_t)PROTO_COMP_POSITION, xy, 8) != 0)
		return -1;
	return emit_comp(b, (uint16_t)PROTO_COMP_KIND, &kind, 4);
}

static int emit_i32(struct bytebuf *b, uint16_t type, int32_t v)
{
	return emit_comp(b, type, &v, 4);
}

static int emit_entities(const struct spot *halls, const struct spot *deer,
			 const struct spot *agent, unsigned char **out, size_t *out_n)
{
	struct bytebuf buf;
	struct proto_obj5_chunk hdr;
	int i;
	uint64_t id;

	memset(&buf, 0, sizeof buf);
	memset(&hdr, 0, sizeof hdr);
	if (bb_add(&buf, &hdr, sizeof hdr) != 0) {
		free(buf.p);
		return -1;
	}
	id = 1;
	for (i = 0; i < NUM_HALLS; i++, id++) {
		if (emit_prefix(&buf, id, 4) != 0 ||
		    emit_pos_kind(&buf, halls[i].y, halls[i].x, RULESET5_KIND_HALL) != 0 ||
		    emit_i32(&buf, (uint16_t)PROTO_COMP_QUANTITY, hall_qty[i]) != 0 ||
		    emit_i32(&buf, (uint16_t)PROTO_COMP_CAPACITY, hall_cap[i]) != 0) {
			free(buf.p);
			return -1;
		}
	}
	for (i = 0; i < NUM_DEER; i++, id++) {
		if (emit_prefix(&buf, id, 3) != 0 ||
		    emit_pos_kind(&buf, deer[i].y, deer[i].x, RULESET5_KIND_DEER) != 0 ||
		    emit_i32(&buf, (uint16_t)PROTO_COMP_QUANTITY, deer_qty[i]) != 0) {
			free(buf.p);
			return -1;
		}
	}
	{
		struct proto_comp_vitals vitals;
		struct proto_comp_identity ident;

		memset(&vitals, 0, sizeof vitals);
		memset(&ident, 0, sizeof ident);
		vitals.health = 100;
		ident.kind = (uint8_t)PROTO_IDENTITY_AGENT;
		ident.actor_id = PROTO_AGENT_ACTOR_BASE + (uint64_t)AGENT_ID;
		/* No inventory and no account. The creator test requires
		 * both to be absent. ENTER adds them on claim.
		 */
		if (emit_prefix(&buf, id, 4) != 0 ||
		    emit_pos_kind(&buf, agent->y, agent->x, RULESET5_KIND_PLAYER) != 0 ||
		    emit_comp(&buf, (uint16_t)PROTO_COMP_VITALS, &vitals,
			      (uint16_t)sizeof vitals) != 0 ||
		    emit_comp(&buf, (uint16_t)PROTO_COMP_IDENTITY, &ident,
			      (uint16_t)sizeof ident) != 0) {
			free(buf.p);
			return -1;
		}
	}
	hdr.magic = PROTO_OBJ5_MAGIC;
	hdr.version = (uint16_t)PROTO_OBJ5_VERSION;
	hdr.entity_count = (uint32_t)(NUM_HALLS + NUM_DEER + 1);
	hdr.generation = 1;
	memcpy(buf.p, &hdr, sizeof hdr);
	*out = buf.p;
	*out_n = buf.n;
	return 0;
}

static int emit_cells(const uint32_t terrain[SIDE][SIDE], unsigned char **out, size_t *out_n)
{
	struct proto_map5_chunk hdr;
	unsigned char *buf;
	size_t n;
	int y;
	int x;
	size_t off;

	n = sizeof hdr + (size_t)SIDE * (size_t)SIDE * sizeof(struct proto_map5_cell);
	buf = calloc(1, n);
	if (buf == NULL)
		return -1;
	memset(&hdr, 0, sizeof hdr);
	hdr.magic = PROTO_MAP5_MAGIC;
	hdr.version = (uint16_t)PROTO_MAP5_VERSION;
	hdr.generation = 1;
	hdr.cell_count = (uint32_t)(SIDE * SIDE);
	memcpy(buf, &hdr, sizeof hdr);
	off = sizeof hdr;
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			struct proto_map5_cell cell;

			memset(&cell, 0, sizeof cell);
			cell.x = x;
			cell.y = y;
			cell.terrain_id = terrain[y][x];
			memcpy(buf + off, &cell, sizeof cell);
			off += sizeof cell;
		}
	}
	*out = buf;
	*out_n = n;
	return 0;
}

static int wrap_store(const unsigned char *cells, size_t cells_n, const unsigned char *ents,
		      size_t ents_n, unsigned char **out, size_t *out_n)
{
	struct proto_store5_hdr hdr;
	struct proto_store5_section sec[2];
	unsigned char *buf;
	size_t ent_off;
	size_t total;

	ent_off = 64u + cells_n;
	ent_off = (ent_off + 7u) & ~(size_t)7u;
	if (ents_n > SIZE_MAX - ent_off)
		return -1;
	total = ent_off + ents_n;
	buf = calloc(1, total);
	if (buf == NULL)
		return -1;
	memset(&hdr, 0, sizeof hdr);
	memset(sec, 0, sizeof sec);
	hdr.magic = PROTO_STORE5_MAGIC;
	hdr.version = (uint16_t)PROTO_STORE5_VERSION;
	hdr.section_count = 2;
	sec[0].type = (uint16_t)PROTO_STORE5_CELLS;
	sec[0].offset = 64;
	sec[0].length = cells_n;
	sec[1].type = (uint16_t)PROTO_STORE5_ENTITIES;
	sec[1].offset = ent_off;
	sec[1].length = ents_n;
	memcpy(buf, &hdr, sizeof hdr);
	memcpy(buf + sizeof hdr, sec, sizeof sec);
	memcpy(buf + 64, cells, cells_n);
	memcpy(buf + ent_off, ents, ents_n);
	*out = buf;
	*out_n = total;
	return 0;
}

static int build_store(uint64_t seed, unsigned char **out, size_t *out_n)
{
	uint32_t terrain[SIDE][SIDE];
	struct spot halls[3];
	struct spot deer[5];
	struct spot agent;
	unsigned char *cells = NULL;
	unsigned char *ents = NULL;
	size_t cells_n = 0;
	size_t ents_n = 0;
	int rc;

	rng_state = seed;
	fill_terrain(terrain);
	if (repair_terrain(terrain) != 0) {
		fprintf(stderr, "map_creator: cannot place hall\n");
		return -1;
	}
	if (place_bodies(terrain, halls, deer, &agent) != 0)
		return -1;
	if (emit_cells(terrain, &cells, &cells_n) != 0 ||
	    emit_entities(halls, deer, &agent, &ents, &ents_n) != 0) {
		fprintf(stderr, "map_creator: out of memory\n");
		free(cells);
		free(ents);
		return -1;
	}
	rc = wrap_store(cells, cells_n, ents, ents_n, out, out_n);
	free(cells);
	free(ents);
	if (rc != 0)
		fprintf(stderr, "map_creator: out of memory\n");
	return rc;
}

int main(int argc, char **argv)
{
	uint64_t seed;
	unsigned char *bytes = NULL;
	size_t n = 0;

	if (argc != 3 || strcmp(argv[1], "--seed") != 0 || parse_u64(argv[2], &seed) != 0) {
		usage();
		return 1;
	}
	if (build_store(seed, &bytes, &n) != 0) {
		free(bytes);
		return 1;
	}
	if (fwrite(bytes, 1, n, stdout) != n) {
		fprintf(stderr, "map_creator: write failed\n");
		free(bytes);
		return 1;
	}
	free(bytes);
	return 0;
}
