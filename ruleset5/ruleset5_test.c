/* ruleset5 against the live STR5 store. Load and apply do not
 * rewrite that file. Movement checks use the loaded cells.
 */

#include "rulesets/ruleset5.h"
#include "view/view.h"
#include "sim_event.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define STORE_PATH "/home/gamed/testgame5/sim/testgame5_10x10.str"
#define SIDE 10
#define ACCOUNT 7ull
#define ACCOUNT2 8ull

static int cheby(int ax, int ay, int bx, int by);
static uint32_t saved_terrain(const unsigned char *bytes, size_t n, int32_t x, int32_t y);
static int spit(const char *path, const unsigned char *bytes, size_t n);
static int section_of(const unsigned char *bytes, size_t n, uint16_t type,
		      const unsigned char **out, size_t *out_n);
static int wrap_store(const unsigned char *cells, size_t cells_n, const unsigned char *ents,
		      size_t ents_n, unsigned char **out, size_t *out_n);
static int copy_store(const char *path);

static int fails;
static uint64_t seq_next = 1;
static uint64_t ticks;
static uint64_t base_gen;

static void expect(int cond, const char *msg)
{
	if (cond)
		return;
	fprintf(stderr, "fail: %s\n", msg);
	fails++;
}

static int slurp(const char *path, unsigned char **out, size_t *n, struct timespec *mt)
{
	int fd;
	struct stat st;
	unsigned char *buf;
	size_t got = 0;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) != 0 || st.st_size < 0) {
		close(fd);
		return -1;
	}
	buf = malloc((size_t)st.st_size + 1u);
	if (buf == NULL) {
		close(fd);
		return -1;
	}
	while (got < (size_t)st.st_size) {
		ssize_t nread = read(fd, buf + got, (size_t)st.st_size - got);

		if (nread < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			close(fd);
			return -1;
		}
		if (nread == 0)
			break;
		got += (size_t)nread;
	}
	close(fd);
	if (got != (size_t)st.st_size) {
		free(buf);
		return -1;
	}
	*out = buf;
	*n = got;
	if (mt != NULL)
		*mt = st.st_mtim;
	return 0;
}

static const struct proto_map5_tail *tail_of(const struct proto_map_chunk *image)
{
	const unsigned char *base = (const unsigned char *)image;
	size_t off = sizeof *image +
		     (size_t)image->cell_count * sizeof(struct proto_map5_cell) +
		     (size_t)PROTO_MAP5_OBJECT_CAP * sizeof(struct proto_map_object);

	return (const struct proto_map5_tail *)(base + off);
}

static const struct proto_map5_pub *pubs_of(const struct proto_map_chunk *image)
{
	return (const struct proto_map5_pub *)(tail_of(image) + 1);
}

static const struct proto_map5_result *results_of(const struct proto_map_chunk *image)
{
	return (const struct proto_map5_result *)(pubs_of(image) + PROTO_MAP5_OBJECT_CAP);
}

static const struct proto_map5_pub *pub_named(const struct proto_map_chunk *image,
					     const char *lit)
{
	const struct proto_map5_tail *tail = tail_of(image);
	const struct proto_map5_pub *pubs = pubs_of(image);
	size_t n = strlen(lit);
	uint32_t i;

	for (i = 0; i < tail->pub_count && i < PROTO_MAP5_OBJECT_CAP; i++) {
		if (pubs[i].name_len == n && memcmp(pubs[i].name, lit, n) == 0)
			return &pubs[i];
	}
	return NULL;
}

static const struct proto_map5_pub *pub_id(const struct proto_map_chunk *image, uint64_t id);

static const struct proto_map5_pub *pub_account(const struct proto_map_chunk *image,
					       uint64_t account)
{
	const struct proto_map5_tail *tail = tail_of(image);
	const struct proto_map5_pub *pubs = pubs_of(image);
	uint32_t i;

	for (i = 0; i < tail->pub_count && i < PROTO_MAP5_OBJECT_CAP; i++) {
		if (pubs[i].account_id == account)
			return &pubs[i];
	}
	return NULL;
}

static const struct proto_map_object *wire_object(const struct proto_map_chunk *image,
						  uint64_t object_id)
{
	const struct proto_map_object *objects;
	uint32_t i;

	objects = (const struct proto_map_object *)((const unsigned char *)(image + 1) +
						    (size_t)image->cell_count *
							    sizeof(struct proto_map5_cell));
	for (i = 0; i < image->object_count && i < PROTO_MAP5_OBJECT_CAP; i++) {
		if (objects[i].object_id == object_id)
			return &objects[i];
	}
	return NULL;
}

static void fill_terrain(const struct proto_map_chunk *image, uint32_t t[SIDE][SIDE])
{
	const struct proto_map5_cell *cells =
		(const struct proto_map5_cell *)(image + 1);
	uint32_t i;
	int x;
	int y;

	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++)
			t[y][x] = 0xffffffffu;
	}
	for (i = 0; i < image->cell_count; i++) {
		if (cells[i].x < 0 || cells[i].y < 0 || cells[i].x >= SIDE ||
		    cells[i].y >= SIDE)
			continue;
		t[cells[i].y][cells[i].x] = cells[i].terrain_id;
	}
}

static int walkable_at(const uint32_t t[SIDE][SIDE], int x, int y)
{
	uint32_t v;

	if (x < 0 || y < 0 || x >= SIDE || y >= SIDE)
		return 0;
	v = t[y][x];
	return v != 0xffffffffu && v != PROTO_TERRAIN_WATER && v != PROTO_TERRAIN_MOUNTAIN;
}

static uint8_t blocked[SIDE][SIDE];

static void fill_blocked(const struct proto_map_chunk *image, uint64_t self_id)
{
	const struct proto_map5_tail *tail = tail_of(image);
	const struct proto_map5_pub *pubs = pubs_of(image);
	uint32_t i;

	memset(blocked, 0, sizeof blocked);
	for (i = 0; i < tail->pub_count && i < PROTO_MAP5_OBJECT_CAP; i++) {
		int x = pubs[i].x;
		int y = pubs[i].y;

		if (pubs[i].object_id == self_id)
			continue;
		if (x < 0 || y < 0 || x >= SIDE || y >= SIDE)
			continue;
		blocked[y][x] = 1;
	}
}

static int can_enter(const uint32_t t[SIDE][SIDE], int x, int y)
{
	return walkable_at(t, x, y) && blocked[y][x] == 0;
}

static int first_walk(const uint32_t t[SIDE][SIDE], int *x, int *y)
{
	int yy;
	int xx;

	for (yy = 0; yy < SIDE; yy++) {
		for (xx = 0; xx < SIDE; xx++) {
			if (!can_enter(t, xx, yy))
				continue;
			*x = xx;
			*y = yy;
			return 1;
		}
	}
	return 0;
}

static int step_of(int x, int y, int nx, int ny, uint16_t *id)
{
	if (nx == x && ny == y + 1) {
		*id = (uint16_t)PROTO_ACTION_W;
		return 1;
	}
	if (nx == x - 1 && ny == y) {
		*id = (uint16_t)PROTO_ACTION_A;
		return 1;
	}
	if (nx == x && ny == y - 1) {
		*id = (uint16_t)PROTO_ACTION_S;
		return 1;
	}
	if (nx == x + 1 && ny == y) {
		*id = (uint16_t)PROTO_ACTION_D;
		return 1;
	}
	return 0;
}

/* Path of walkable cells from (sx,sy) to (tx,ty), not including the
 * start. Returns the number of steps, or -1 when no path exists.
 */
static int path_to(const uint32_t t[SIDE][SIDE], int sx, int sy, int tx, int ty,
		   uint16_t *dirs, int cap)
{
	int prev[SIDE][SIDE];
	int seen[SIDE][SIDE];
	struct {
		int x;
		int y;
	} q[SIDE * SIDE];
	int qh = 0;
	int qt = 0;
	int rev[SIDE * SIDE];
	int nrev = 0;
	int x;
	int y;
	static const int dx[4] = {0, -1, 0, 1};
	static const int dy[4] = {1, 0, -1, 0};

	if (!can_enter(t, sx, sy) || !can_enter(t, tx, ty))
		return -1;
	memset(seen, 0, sizeof seen);
	memset(prev, 0xff, sizeof prev);
	q[qt].x = sx;
	q[qt].y = sy;
	qt++;
	seen[sy][sx] = 1;
	while (qh < qt) {
		int cx = q[qh].x;
		int cy = q[qh].y;
		int k;

		qh++;
		if (cx == tx && cy == ty)
			break;
		for (k = 0; k < 4; k++) {
			int nx = cx + dx[k];
			int ny = cy + dy[k];

			if (!can_enter(t, nx, ny) || seen[ny][nx])
				continue;
			seen[ny][nx] = 1;
			prev[ny][nx] = cy * SIDE + cx;
			q[qt].x = nx;
			q[qt].y = ny;
			qt++;
		}
	}
	if (!seen[ty][tx])
		return -1;
	x = tx;
	y = ty;
	while (!(x == sx && y == sy)) {
		int parent = prev[y][x];

		if (parent < 0 || nrev >= SIDE * SIDE)
			return -1;
		rev[nrev++] = y * SIDE + x;
		x = parent % SIDE;
		y = parent / SIDE;
	}
	if (nrev > cap)
		return -1;
	for (x = 0; x < nrev; x++) {
		int idx = rev[nrev - 1 - x];
		int nx = idx % SIDE;
		int ny = idx / SIDE;
		int px;
		int py;

		if (x == 0) {
			px = sx;
			py = sy;
		} else {
			int pidx = rev[nrev - x];

			px = pidx % SIDE;
			py = pidx / SIDE;
		}
		if (!step_of(px, py, nx, ny, &dirs[x]))
			return -1;
	}
	return nrev;
}

/* Stand on a reachable walkable cell that borders `terrain`.
 * terrain 0 means a step that leaves the grid. Writes the stand
 * cell and the direction of the bad step.
 */
static int find_reject(const uint32_t t[SIDE][SIDE], int sx, int sy, uint32_t terrain,
		       int *ox, int *oy, uint16_t *dir)
{
	int seen[SIDE][SIDE];
	struct {
		int x;
		int y;
	} q[SIDE * SIDE];
	int qh = 0;
	int qt = 0;
	static const int dx[4] = {0, -1, 0, 1};
	static const int dy[4] = {1, 0, -1, 0};
	static const uint16_t ids[4] = {
		PROTO_ACTION_W, PROTO_ACTION_A, PROTO_ACTION_S, PROTO_ACTION_D
	};

	if (!can_enter(t, sx, sy))
		return 0;
	memset(seen, 0, sizeof seen);
	q[qt].x = sx;
	q[qt].y = sy;
	qt++;
	seen[sy][sx] = 1;
	while (qh < qt) {
		int cx = q[qh].x;
		int cy = q[qh].y;
		int k;

		qh++;
		for (k = 0; k < 4; k++) {
			int nx = cx + dx[k];
			int ny = cy + dy[k];

			if (terrain == 0) {
				if (nx < 0 || ny < 0 || nx >= SIDE || ny >= SIDE) {
					*ox = cx;
					*oy = cy;
					*dir = ids[k];
					return 1;
				}
			} else if (nx >= 0 && ny >= 0 && nx < SIDE && ny < SIDE &&
				   t[ny][nx] == terrain) {
				*ox = cx;
				*oy = cy;
				*dir = ids[k];
				return 1;
			}
			if (!can_enter(t, nx, ny) || seen[ny][nx])
				continue;
			seen[ny][nx] = 1;
			q[qt].x = nx;
			q[qt].y = ny;
			qt++;
		}
	}
	return 0;
}

static void close_tick(const struct sim_ruleset *rs, void *image)
{
	struct proto_action end;

	memset(&end, 0, sizeof end);
	rs->apply(image, &end);
	ticks++;
}

static void apply_at_open(const struct sim_ruleset *rs, void *image, uint64_t actor, uint16_t id,
			 int32_t x, int32_t y, uint64_t target, uint16_t code, uint32_t detail)
{
	struct proto_action slot;
	const struct proto_map_chunk *chunk = image;
	const struct proto_map5_tail *tail;
	const struct proto_map5_result *row;

	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = actor;
	slot.action_id = id;
	slot.x = x;
	slot.y = y;
	slot.target_id = target;
	rs->apply(image, &slot);
	tail = tail_of(chunk);
	expect(tail->sim_tick == ticks, "open sim_tick");
	expect(chunk->generation == base_gen + ticks, "open generation");
	if (tail->result_count < 1) {
		expect(0, "open result");
		return;
	}
	row = &results_of(chunk)[tail->result_count - 1u];
	expect(row->result_code == code, "open code");
	expect(row->detail == detail, "open detail");
}

static void apply_open(const struct sim_ruleset *rs, void *image, uint64_t actor, uint16_t id,
		      uint64_t target, uint16_t code, uint32_t detail)
{
	struct proto_action slot;
	const struct proto_map_chunk *chunk = image;
	const struct proto_map5_tail *tail;
	const struct proto_map5_result *row;

	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = actor;
	slot.action_id = id;
	slot.target_id = target;
	rs->apply(image, &slot);
	tail = tail_of(chunk);
	expect(tail->sim_tick == ticks, "open sim_tick");
	expect(chunk->generation == base_gen + ticks, "open generation");
	if (tail->result_count < 1) {
		expect(0, "open result");
		return;
	}
	row = &results_of(chunk)[tail->result_count - 1u];
	expect(row->result_code == code, "open code");
	expect(row->detail == detail, "open detail");
}

static void play(const struct sim_ruleset *rs, void *image, uint64_t actor, uint16_t id,
		 uint64_t target, uint16_t code, uint32_t detail)
{
	struct proto_action slot;
	const struct proto_map_chunk *chunk = image;
	const struct proto_map5_tail *tail;
	const struct proto_map5_result *row;

	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = actor;
	slot.action_id = id;
	slot.target_id = target;
	rs->apply(image, &slot);
	close_tick(rs, image);
	tail = tail_of(chunk);
	expect(tail->sim_tick == ticks, "sim_tick");
	expect(chunk->generation == base_gen + ticks, "generation");
	if (tail->result_count < 1) {
		expect(0, "result count");
		return;
	}
	row = &results_of(chunk)[tail->result_count - 1u];
	expect(row->seq == slot.seq, "result seq");
	expect(row->actor_id == actor, "result actor");
	expect(row->action_id == id, "result action");
	expect(row->result_code == code, "result code");
	expect(row->detail == detail, "result detail");
}

static int legal_has(const struct sim_ruleset *rs, const struct proto_map_chunk *image,
		     uint64_t observer, uint16_t id)
{
	uint16_t ids[16];
	uint32_t n = 16;
	uint32_t i;

	if (rs->legal_actions(image, observer, ids, &n) != 0)
		return 0;
	for (i = 0; i < n; i++) {
		if (ids[i] == id)
			return 1;
	}
	return 0;
}

static const struct proto_map5_affords *affords_of(const struct proto_map_chunk *image)
{
	return (const struct proto_map5_affords *)(results_of(image) + PROTO_MAP5_RESULT_CAP);
}

static const struct proto_map5_cargos *cargos_of(const struct proto_map_chunk *image)
{
	return (const struct proto_map5_cargos *)(affords_of(image) + 1);
}

static const struct proto_map5_cargo_pack *pack_of(const struct proto_map_chunk *image,
						  uint64_t account)
{
	const struct proto_map5_cargos *cargos = cargos_of(image);
	uint32_t i;

	if (cargos->pack_count > PROTO_MAP5_CARGO_PACKS)
		return NULL;
	for (i = 0; i < cargos->pack_count; i++) {
		if (cargos->packs[i].account_id == account)
			return &cargos->packs[i];
	}
	return NULL;
}

static int cargo_name_is(const struct proto_map5_cargo_item *it, const char *lit)
{
	size_t n = strlen(lit);

	return it->name_len == n && memcmp(it->name, lit, n) == 0;
}

static const struct proto_map5_afford_actor *afford_actor(const struct proto_map_chunk *image,
							 uint64_t actor)
{
	const struct proto_map5_affords *map = affords_of(image);
	uint32_t i;

	if (map->actor_count > PROTO_MAP5_AFFORD_ACTORS)
		return NULL;
	for (i = 0; i < map->actor_count; i++) {
		if (map->actors[i].actor_id == actor)
			return &map->actors[i];
	}
	return NULL;
}

static int afford_has_cell(const struct proto_map_chunk *image, uint64_t actor, uint16_t action,
			   int32_t x, int32_t y)
{
	const struct proto_map5_afford_actor *who = afford_actor(image, actor);
	uint32_t i;

	if (who == NULL || who->action_count > PROTO_MAP5_AFFORD_ACTIONS)
		return 0;
	for (i = 0; i < who->action_count; i++) {
		const struct proto_map5_afford_action *act = &who->actions[i];
		uint32_t t;

		if (act->action_id != action || act->target_count > PROTO_MAP5_AFFORD_TARGETS)
			continue;
		for (t = 0; t < act->target_count; t++) {
			if (act->targets[t].entity_id == 0 && act->targets[t].x == x &&
			    act->targets[t].y == y)
				return 1;
		}
	}
	return 0;
}

static int action_toward(const struct proto_map_chunk *image, uint64_t actor, int32_t x, int32_t y,
			 uint16_t *id)
{
	const struct proto_map5_afford_actor *who = afford_actor(image, actor);
	uint32_t i;

	if (who == NULL || who->action_count > PROTO_MAP5_AFFORD_ACTIONS)
		return 0;
	for (i = 0; i < who->action_count; i++) {
		const struct proto_map5_afford_action *act = &who->actions[i];
		uint32_t t;

		if (act->target_count > PROTO_MAP5_AFFORD_TARGETS)
			return 0;
		for (t = 0; t < act->target_count; t++) {
			if (act->targets[t].entity_id != 0 || act->targets[t].x != x ||
			    act->targets[t].y != y)
				continue;
			*id = act->action_id;
			return 1;
		}
	}
	return 0;
}

/* The published movement set matches cells this actor can enter. */
static void expect_move_set(const struct sim_ruleset *rs, const struct proto_map_chunk *image,
			    uint64_t observer, const uint32_t t[SIDE][SIDE])
{
	const struct proto_map5_pub *self = pub_account(image, observer);
	const struct proto_map5_affords *map = affords_of(image);
	const struct proto_map5_afford_actor *actor;
	uint16_t ids[8];
	uint32_t n = 8;
	uint32_t i;
	uint32_t want_n = 0;
	uint16_t want_id[4];
	int32_t want_x[4];
	int32_t want_y[4];
	static const uint16_t dirs[4] = {
		PROTO_ACTION_W, PROTO_ACTION_A, PROTO_ACTION_S, PROTO_ACTION_D
	};
	static const int dx[4] = {0, -1, 0, 1};
	static const int dy[4] = {1, 0, -1, 0};

	expect(map->actor_count <= PROTO_MAP5_AFFORD_ACTORS, "actor cap");
	expect(rs->legal_actions(image, observer, ids, &n) == 0, "legal");
	expect(!legal_has(rs, image, observer, (uint16_t)PROTO_ACTION_ENTER), "no enter");
	expect(!legal_has(rs, image, observer, (uint16_t)PROTO_ACTION_LEAVE), "no leave");
	if (observer == 0 || self == NULL) {
		expect(n == 0, "no actions without an actor");
		expect(afford_actor(image, observer) == NULL, "observer absent");
		return;
	}
	for (i = 0; i < 4; i++) {
		int nx = self->x + dx[i];
		int ny = self->y + dy[i];

		if (!walkable_at(t, nx, ny))
			continue;
		fill_blocked(image, self->object_id);
		if (blocked[ny][nx])
			continue;
		want_id[want_n] = dirs[i];
		want_x[want_n] = nx;
		want_y[want_n] = ny;
		want_n++;
	}
	expect(n >= want_n && n - want_n <= 2u, "legal count");
	for (i = 0; i < want_n && i < n; i++)
		expect(ids[i] == want_id[i], "legal order");
	for (i = want_n; i < n; i++)
		expect(ids[i] == (uint16_t)PROTO_ACTION_HARVEST ||
			       ids[i] == (uint16_t)PROTO_ACTION_DEPOSIT,
		       "cargo id follows movement");
	actor = afford_actor(image, observer);
	expect(actor != NULL && actor->action_count == n, "affordance actions");
	if (actor == NULL)
		return;
	for (i = 0; i < want_n && i < actor->action_count; i++) {
		const struct proto_map5_afford_action *act = &actor->actions[i];

		expect(act->action_id == want_id[i], "affordance id");
		expect(act->target_count == 1, "one cell");
		expect(act->targets[0].entity_id == 0, "cell target");
		expect(act->targets[0].x == want_x[i] && act->targets[0].y == want_y[i],
		       "destination cell");
	}
	for (i = want_n; i < actor->action_count && i < PROTO_MAP5_AFFORD_ACTIONS; i++) {
		const struct proto_map5_afford_action *act = &actor->actions[i];
		int dx;
		int dy;

		expect(act->action_id == ids[i], "cargo id");
		expect(act->target_count == 1 && act->targets[0].entity_id != 0, "one entity");
		dx = self->x > act->targets[0].x ? self->x - act->targets[0].x
						 : act->targets[0].x - self->x;
		dy = self->y > act->targets[0].y ? self->y - act->targets[0].y
						 : act->targets[0].y - self->y;
		expect(dx <= 1 && dy <= 1, "cargo target in range");
	}
}

/* Name table bytes that follow the object list on a ruleset5 snapshot. */
static int wire_has_name(const struct proto_map_chunk *image, const char *lit)
{
	const struct proto_map5_tail *tail = tail_of(image);
	const struct proto_map5_pub *pubs = pubs_of(image);
	unsigned char buf[4096];
	size_t used = 0;
	struct proto_view_names hdr;
	uint32_t i;
	uint32_t count = 0;
	size_t off;
	size_t nlit = strlen(lit);

	memset(&hdr, 0, sizeof hdr);
	for (i = 0; i < tail->pub_count && i < PROTO_MAP5_OBJECT_CAP; i++) {
		if (pubs[i].name_len > 0 && pubs[i].name_len <= PROTO_VIEW_NAME_MAX)
			count++;
	}
	hdr.count = count;
	if (sizeof hdr > sizeof buf)
		return 0;
	memcpy(buf, &hdr, sizeof hdr);
	used = sizeof hdr;
	for (i = 0; i < tail->pub_count && i < PROTO_MAP5_OBJECT_CAP; i++) {
		struct proto_view_name name;
		uint16_t len = pubs[i].name_len;
		size_t pad;

		if (len == 0 || len > PROTO_VIEW_NAME_MAX)
			continue;
		memset(&name, 0, sizeof name);
		name.object_id = pubs[i].object_id;
		name.len = len;
		pad = (4u - ((size_t)len % 4u)) % 4u;
		if (used + sizeof name + len + pad > sizeof buf)
			return 0;
		memcpy(buf + used, &name, sizeof name);
		used += sizeof name;
		memcpy(buf + used, pubs[i].name, len);
		used += len;
		memset(buf + used, 0, pad);
		used += pad;
	}
	off = sizeof hdr;
	for (i = 0; i < count; i++) {
		struct proto_view_name name;
		size_t pad;

		if (off + sizeof name > used)
			return 0;
		memcpy(&name, buf + off, sizeof name);
		off += sizeof name;
		if (off + name.len > used)
			return 0;
		if (name.len == nlit && memcmp(buf + off, lit, nlit) == 0)
			return 1;
		pad = (4u - ((size_t)name.len % 4u)) % 4u;
		off += name.len + pad;
	}
	return 0;
}

static void expect_snapshot_tick(const struct proto_map_chunk *image, uint64_t tick)
{
	struct proto_view_snapshot snap;
	const struct proto_map5_tail *tail = tail_of(image);

	memset(&snap, 0, sizeof snap);
	snap.generation = image->generation;
	snap.flags = image->flags;
	snap.cell_count = image->cell_count;
	snap.object_count = image->object_count;
	snap.ruleset_id = 5;
	snap.sim_tick = tail->sim_tick;
	snap.world_version = tail->world_version;
	expect(sizeof snap == 56u, "snapshot size");
	expect(snap.sim_tick == tick, "snapshot sim_tick");
	expect(snap.world_version == tail->world_version, "snapshot world_version");
	expect(snap.ruleset_id == 5u, "snapshot ruleset");
}

static void walk_path(const struct sim_ruleset *rs, void *image, const uint32_t t[SIDE][SIDE],
		      int tx, int ty)
{
	const struct proto_map5_pub *self;
	uint16_t dirs[SIDE * SIDE];
	int n;
	int i;
	int x;
	int y;

	self = pub_account(image, ACCOUNT);
	expect(self != NULL, "walker");
	if (self == NULL)
		return;
	fill_blocked(image, self->object_id);
	x = self->x;
	y = self->y;
	if (x == tx && y == ty)
		return;
	n = path_to(t, x, y, tx, ty, dirs, SIDE * SIDE);
	expect(n >= 0, "path");
	if (n < 0)
		return;
	for (i = 0; i < n; i++) {
		play(rs, image, ACCOUNT, dirs[i], 0, (uint16_t)PROTO_RESULT_OK, 0);
		self = pub_account(image, ACCOUNT);
		expect(self != NULL, "walker moved");
		if (self == NULL)
			return;
		x = self->x;
		y = self->y;
	}
	expect(x == tx && y == ty, "arrived");
}

static void reject_into(const struct sim_ruleset *rs, void *image, const uint32_t t[SIDE][SIDE],
			uint32_t terrain)
{
	const struct proto_map5_pub *self;
	int sx;
	int sy;
	int ox;
	int oy;
	uint16_t dir = 0;
	int32_t px;
	int32_t py;

	self = pub_account(image, ACCOUNT);
	expect(self != NULL, "reject actor");
	if (self == NULL)
		return;
	fill_blocked(image, self->object_id);
	sx = self->x;
	sy = self->y;
	expect(find_reject(t, sx, sy, terrain, &ox, &oy, &dir), "reject cell");
	walk_path(rs, image, t, ox, oy);
	self = pub_account(image, ACCOUNT);
	expect(self != NULL, "reject stand");
	if (self == NULL)
		return;
	px = self->x;
	py = self->y;
	expect(!legal_has(rs, image, ACCOUNT, dir), "bad step absent");
	play(rs, image, ACCOUNT, dir, 0, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	self = pub_account(image, ACCOUNT);
	expect(self != NULL && self->x == px && self->y == py, "position held");
}

static int same_bytes(const char *path, const unsigned char *before, size_t n,
		      struct timespec mt)
{
	unsigned char *now = NULL;
	size_t now_n = 0;
	struct timespec now_mt;
	int ok;

	if (slurp(path, &now, &now_n, &now_mt) != 0)
		return 0;
	ok = now_n == n && memcmp(now, before, n) == 0 && now_mt.tv_sec == mt.tv_sec &&
	     now_mt.tv_nsec == mt.tv_nsec;
	free(now);
	return ok;
}

static void check_live(const struct sim_ruleset *rs)
{
	unsigned char *store = NULL;
	size_t store_n = 0;
	struct timespec store_mt;
	const unsigned char *cells = NULL;
	size_t cells_n = 0;
	void *image = NULL;
	uint64_t nbytes = 0;
	struct proto_map_chunk *chunk;
	const struct proto_map5_pub *deer;
	const struct proto_map5_pub *hall;
	const struct proto_map5_pub *self;
	uint32_t terrain[SIDE][SIDE];
	uint32_t hist[6];
	int x;
	int y;
	int bx;
	int by;
	uint16_t step;
	int32_t step_x;
	int32_t step_y;
	const struct proto_map5_afford_actor *actor;

	expect(slurp(STORE_PATH, &store, &store_n, &store_mt) == 0, "read store");
	expect(store_n == 1840u, "fixture size");
	expect(section_of(store, store_n, (uint16_t)PROTO_STORE5_CELLS, &cells, &cells_n) == 0 &&
		       cells_n == 1632u,
	       "cells section");
	if (rs->load(STORE_PATH, &image, &nbytes) != 0) {
		expect(0, "load");
		free(store);
		return;
	}
	chunk = image;
	base_gen = chunk->generation;
	expect(nbytes == proto_map5_image_bytes(100), "image bytes");
	expect(chunk->magic == PROTO_MAP5_MAGIC, "magic");
	expect(chunk->version == PROTO_MAP5_VERSION, "version");
	expect(chunk->cell_count == 100u, "cells");
	expect(chunk->object_count == 2u, "objects");
	expect(base_gen == 1u, "file generation");
	expect(tail_of(chunk)->sim_tick == 0, "sim_tick starts at 0");
	expect(tail_of(chunk)->result_count == 0, "no results yet");
	expect(cells != NULL && cells_n == sizeof *chunk + 100u * sizeof(struct proto_map5_cell) &&
		       memcmp((unsigned char *)chunk + sizeof *chunk, cells + sizeof *chunk,
			      100u * sizeof(struct proto_map5_cell)) == 0,
	       "cells match file");
	fill_terrain(chunk, terrain);
	memset(hist, 0, sizeof hist);
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			if (terrain[y][x] >= 1 && terrain[y][x] <= 5)
				hist[terrain[y][x]]++;
		}
	}
	expect(hist[1] == 3 && hist[2] == 6 && hist[3] == 51 && hist[4] == 20 &&
		       hist[5] == 20,
	       "terrain counts");
	expect(terrain[0][0] == PROTO_TERRAIN_WATER, "origin water");
	expect(terrain[3][6] == PROTO_TERRAIN_FOREST, "deer cell");
	expect(terrain[4][2] == PROTO_TERRAIN_PLAINS, "hall cell");
	expect(terrain[9][9] == PROTO_TERRAIN_MOUNTAIN, "corner mountain");
	deer = pub_named(chunk, "deer");
	hall = pub_named(chunk, "hall");
	expect(deer != NULL && deer->object_id == 1 && deer->x == 6 && deer->y == 3, "deer");
	expect(deer != NULL && deer->designation_id == 10 && deer->quantity == 5 &&
		       deer->capacity == 5,
	       "deer components");
	expect(hall != NULL && hall->object_id == 2 && hall->x == 2 && hall->y == 4, "hall");
	expect(hall != NULL && hall->designation_id == 20 && hall->quantity == 0 &&
		       hall->capacity == 100 && hall->inventory_count == 0,
	       "hall components");
	expect(wire_has_name(chunk, "deer") && wire_has_name(chunk, "hall"), "names");
	expect_snapshot_tick(chunk, 0);
	expect(affords_of(chunk)->actor_count == 0, "no actors yet");
	fill_blocked(chunk, 0);
	expect_move_set(rs, chunk, 0, terrain);
	expect_move_set(rs, chunk, ACCOUNT, terrain);
	fill_blocked(chunk, 0);
	expect(first_walk(terrain, &x, &y), "spawn cell");
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL && self->x == x && self->y == y, "spawn");
	expect(self != NULL && self->object_id == PROTO_PLAYER_OBJECT_BASE + ACCOUNT &&
		       self->designation_id == 30 && self->inventory_cap == 8 &&
		       self->inventory_count == 0,
	       "player");
	{
		const struct proto_map_object *body =
			wire_object(chunk, PROTO_PLAYER_OBJECT_BASE + ACCOUNT);
		const struct proto_map_object *deer_w = wire_object(chunk, 1);
		const struct proto_map_object *hall_w = wire_object(chunk, 2);

		expect(body != NULL && body->agent_mark == 1 && body->health == 100 &&
			       body->thirst == 0 && body->hunger == 0 &&
			       body->actor_id == ACCOUNT,
		       "player vitals");
		expect(deer_w != NULL && deer_w->agent_mark == 0 && deer_w->actor_id == 0 &&
			       deer_w->health == 0,
		       "deer is not an agent");
		expect(hall_w != NULL && hall_w->agent_mark == 0 && hall_w->actor_id == 0,
		       "hall is not an agent");
	}
	expect(wire_has_name(chunk, "player"), "player name");
	expect_snapshot_tick(chunk, ticks);
	expect_move_set(rs, chunk, ACCOUNT, terrain);
	{
		int32_t px = self != NULL ? self->x : -1;
		int32_t py = self != NULL ? self->y : -1;

		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0,
		     (uint16_t)PROTO_RESULT_OK, 0);
		self = pub_account(chunk, ACCOUNT);
		expect(self != NULL && self->x == px && self->y == py, "second enter");
	}
	expect_move_set(rs, chunk, ACCOUNT, terrain);
	reject_into(rs, image, terrain, PROTO_TERRAIN_WATER);
	reject_into(rs, image, terrain, 0);
	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL, "actor before race");
	if (self == NULL)
		goto done;
	fill_blocked(chunk, 0);
	expect(first_walk(terrain, &bx, &by), "second spawn");
	expect(action_toward(chunk, ACCOUNT, bx, by, &step), "spawn cell is afforded");
	expect(afford_has_cell(chunk, ACCOUNT, step, bx, by), "listed before the block");
	apply_open(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_ENTER, 0,
		   (uint16_t)PROTO_RESULT_OK, 0);
	hall = pub_account(chunk, ACCOUNT2);
	expect(hall != NULL && hall->x == bx && hall->y == by, "second player");
	expect(afford_has_cell(chunk, ACCOUNT, step, bx, by), "stale listing");
	apply_open(rs, image, ACCOUNT, step, 0, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	self = pub_account(chunk, ACCOUNT);
	hall = pub_account(chunk, ACCOUNT2);
	expect(self != NULL && self->x == x && self->y == y, "blocked move stays");
	expect(hall != NULL && hall->x == bx && hall->y == by, "blocker stays");
	close_tick(rs, image);
	expect_move_set(rs, chunk, ACCOUNT, terrain);
	expect_move_set(rs, chunk, ACCOUNT2, terrain);
	expect(!afford_has_cell(chunk, ACCOUNT, step, bx, by), "next snapshot drops the cell");
	reject_into(rs, image, terrain, PROTO_TERRAIN_MOUNTAIN);
	self = pub_account(chunk, ACCOUNT);
	actor = self != NULL ? afford_actor(chunk, ACCOUNT) : NULL;
	expect(actor != NULL && actor->action_count >= 1 && actor->actions[0].target_count == 1,
	       "a legal step");
	if (actor == NULL || actor->action_count < 1 || actor->actions[0].target_count < 1)
		goto done;
	step = actor->actions[0].action_id;
	step_x = actor->actions[0].targets[0].x;
	step_y = actor->actions[0].targets[0].y;
	apply_open(rs, image, ACCOUNT, step, 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL && self->x == step_x && self->y == step_y, "first step");
	expect(afford_has_cell(chunk, ACCOUNT, step, step_x, step_y), "map not rebuilt yet");
	apply_open(rs, image, ACCOUNT, step, 0, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL && self->x == step_x && self->y == step_y, "second step refused");
	close_tick(rs, image);
	expect_move_set(rs, chunk, ACCOUNT, terrain);
	expect(!afford_has_cell(chunk, ACCOUNT, step, step_x, step_y), "set follows the move");
	deer = pub_named(chunk, "deer");
	hall = pub_named(chunk, "hall");
	expect(deer != NULL && deer->x == 6 && deer->y == 3 && deer->quantity == 5, "deer stays");
	expect(hall != NULL && hall->x == 2 && hall->y == 4 && hall->quantity == 0, "hall stays");
	if (deer == NULL || hall == NULL)
		goto done;
	self = pub_account(chunk, ACCOUNT);
	/* reject_into can finish on a neighbor of the deer. An empty
	 * pack still leaves deposit off the set.
	 */
	if (self != NULL && cheby(self->x, self->y, deer->x, deer->y) > 1)
		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
		     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	else
		expect(legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST),
		       "harvest beside the deer");
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, hall->object_id,
	     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	expect(wire_has_name(chunk, "deer") && wire_has_name(chunk, "hall"), "names remain");
	expect_snapshot_tick(chunk, ticks);
	expect(ticks > 0, "tick advanced");
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_LEAVE, 0, (uint16_t)PROTO_RESULT_OK, 0);
	play(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_LEAVE, 0, (uint16_t)PROTO_RESULT_OK, 0);
	expect(pub_account(chunk, ACCOUNT) == NULL && pub_account(chunk, ACCOUNT2) == NULL,
	       "players left");
	expect(affords_of(chunk)->actor_count == 0, "no actors after leave");
	expect(chunk->object_count == 2u, "deer and hall remain");
done:
	free(image);
	expect(same_bytes(STORE_PATH, store, store_n, store_mt), "store file unchanged");
	free(store);
}

/* An empty entity section loads as empty. The ruleset does not add scenery. */
static void check_empty_section(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-empty-XXXXXX";
	char store_path[256];
	unsigned char *store = NULL;
	unsigned char *wrapped = NULL;
	const unsigned char *cells = NULL;
	size_t store_n = 0;
	size_t cells_n = 0;
	size_t wrapped_n = 0;
	struct proto_obj5_chunk empty;
	void *image = NULL;
	uint64_t nbytes = 0;
	struct proto_map_chunk *chunk;

	expect(mkdtemp(dir) != NULL, "empty dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	expect(slurp(STORE_PATH, &store, &store_n, NULL) == 0, "empty source");
	if (store == NULL)
		goto done;
	expect(section_of(store, store_n, (uint16_t)PROTO_STORE5_CELLS, &cells, &cells_n) == 0,
	       "empty cells");
	if (cells == NULL)
		goto done;
	memset(&empty, 0, sizeof empty);
	empty.magic = PROTO_OBJ5_MAGIC;
	empty.version = (uint16_t)PROTO_OBJ5_VERSION;
	empty.entity_count = 0;
	empty.generation = 1;
	expect(wrap_store(cells, cells_n, (const unsigned char *)&empty, sizeof empty, &wrapped,
			  &wrapped_n) == 0,
	       "wrap empty entities");
	if (wrapped == NULL)
		goto done;
	expect(spit(store_path, wrapped, wrapped_n) == 0, "write empty store");
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "empty load");
		goto done;
	}
	chunk = image;
	expect(chunk->object_count == 0, "empty section has no objects");
	expect(pub_named(image, "deer") == NULL && pub_named(image, "hall") == NULL,
	       "empty section adds no scenery");
	expect(affords_of(image)->actor_count == 0, "empty section has no actors");
done:
	free(image);
	free(wrapped);
	free(store);
	unlink(store_path);
	rmdir(dir);
}

static void check_bad_magic(const struct sim_ruleset *rs)
{
	char path[] = "/tmp/ruleset5-bad-XXXXXX";
	struct proto_map_chunk chunk;
	int fd;
	void *image = NULL;
	uint64_t nbytes = 0;
	int i;

	fd = mkstemp(path);
	expect(fd >= 0, "bad temp");
	if (fd < 0)
		return;
	memset(&chunk, 0, sizeof chunk);
	chunk.magic = PROTO_MAP_MAGIC;
	chunk.version = (uint16_t)PROTO_LAYOUT_VERSION;
	chunk.cell_count = 100;
	expect(write(fd, &chunk, sizeof chunk) == (ssize_t)sizeof chunk, "bad header");
	for (i = 0; i < 100; i++) {
		struct proto_map_cell cell;

		memset(&cell, 0, sizeof cell);
		cell.x = i % 10;
		cell.y = i / 10;
		cell.material_id = 3;
		if (write(fd, &cell, sizeof cell) != (ssize_t)sizeof cell)
			expect(0, "bad cell");
	}
	close(fd);
	expect(rs->load(path, &image, &nbytes) != 0, "MAP1 refused");
	expect(image == NULL, "no image");
	free(image);
	image = NULL;
	unlink(path);
	{
		char raw[] = "/tmp/ruleset5-raw-XXXXXX";
		unsigned char *store = NULL;
		const unsigned char *cells = NULL;
		size_t store_n = 0;
		size_t cells_n = 0;
		int raw_fd;

		raw_fd = mkstemp(raw);
		expect(raw_fd >= 0, "raw temp");
		if (raw_fd < 0)
			return;
		close(raw_fd);
		expect(slurp(STORE_PATH, &store, &store_n, NULL) == 0, "raw source");
		expect(store != NULL &&
			       section_of(store, store_n, (uint16_t)PROTO_STORE5_CELLS, &cells,
					  &cells_n) == 0,
		       "raw cells");
		if (cells != NULL)
			expect(spit(raw, cells, cells_n) == 0, "write raw cells");
		expect(rs->load(raw, &image, &nbytes) != 0, "raw MAP5 refused");
		expect(image == NULL, "raw image");
		free(image);
		free(store);
		unlink(raw);
	}
}

static int spit(const char *path, const unsigned char *bytes, size_t n)
{
	int fd;
	size_t got = 0;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	while (got < n) {
		ssize_t wrote = write(fd, bytes + got, n - got);

		if (wrote < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		if (wrote == 0) {
			close(fd);
			return -1;
		}
		got += (size_t)wrote;
	}
	if (close(fd) != 0)
		return -1;
	return 0;
}

/* 0 selects the section. 1 means the buffer is not STR5, so the
 * caller keeps the raw MAP5 or OBJ5 bytes.
 */
static int section_of(const unsigned char *bytes, size_t n, uint16_t type,
		      const unsigned char **out, size_t *out_n)
{
	struct proto_store5_hdr hdr;
	struct proto_store5_section sec[8];
	uint16_t i;
	uint16_t count;

	if (bytes == NULL || n < sizeof hdr)
		return -1;
	memcpy(&hdr, bytes, sizeof hdr);
	if (hdr.magic != PROTO_STORE5_MAGIC)
		return 1;
	if (hdr.version != PROTO_STORE5_VERSION || hdr.section_count == 0 ||
	    hdr.section_count > 8)
		return -1;
	if (n < sizeof hdr + (size_t)hdr.section_count * sizeof sec[0])
		return -1;
	count = hdr.section_count;
	memcpy(sec, bytes + sizeof hdr, (size_t)count * sizeof sec[0]);
	for (i = 0; i < count; i++) {
		if (sec[i].type != type)
			continue;
		if (sec[i].offset > n || sec[i].length > n - (size_t)sec[i].offset)
			return -1;
		*out = bytes + (size_t)sec[i].offset;
		*out_n = (size_t)sec[i].length;
		return 0;
	}
	return -1;
}

static int as_section(const unsigned char *bytes, size_t n, uint16_t type,
		      const unsigned char **out, size_t *out_n)
{
	int rc = section_of(bytes, n, type, out, out_n);

	if (rc > 0) {
		*out = bytes;
		*out_n = n;
		return 0;
	}
	return rc;
}

static int same_store_generation(const unsigned char *bytes, size_t n)
{
	const unsigned char *cells;
	const unsigned char *ents;
	size_t cells_n = 0;
	size_t ents_n = 0;
	struct proto_map5_chunk map_hdr;
	struct proto_obj5_chunk obj_hdr;

	if (section_of(bytes, n, (uint16_t)PROTO_STORE5_CELLS, &cells, &cells_n) != 0 ||
	    section_of(bytes, n, (uint16_t)PROTO_STORE5_ENTITIES, &ents, &ents_n) != 0)
		return 0;
	if (cells_n < sizeof map_hdr || ents_n < sizeof obj_hdr)
		return 0;
	memcpy(&map_hdr, cells, sizeof map_hdr);
	memcpy(&obj_hdr, ents, sizeof obj_hdr);
	return map_hdr.generation == obj_hdr.generation;
}

static int obj_has_account(const unsigned char *bytes, size_t n, uint64_t account)
{
	struct proto_obj5_chunk hdr;
	size_t off;
	uint32_t e;

	if (as_section(bytes, n, (uint16_t)PROTO_STORE5_ENTITIES, &bytes, &n) != 0)
		return 0;
	if (n < sizeof hdr)
		return 0;
	memcpy(&hdr, bytes, sizeof hdr);
	if (hdr.magic != PROTO_OBJ5_MAGIC || hdr.version != PROTO_OBJ5_VERSION)
		return 0;
	off = sizeof hdr;
	for (e = 0; e < hdr.entity_count; e++) {
		uint16_t comps;
		uint16_t i;

		if (off + PROTO_OBJ5_ENTITY_BYTES > n)
			return 0;
		memcpy(&comps, bytes + off + 8, sizeof comps);
		off += PROTO_OBJ5_ENTITY_BYTES;
		for (i = 0; i < comps; i++) {
			uint16_t type;
			uint16_t sz;
			uint64_t got;

			if (off + sizeof(struct proto_comp_hdr) > n)
				return 0;
			memcpy(&type, bytes + off, sizeof type);
			memcpy(&sz, bytes + off + 2, sizeof sz);
			off += sizeof(struct proto_comp_hdr);
			if (off + sz > n)
				return 0;
			if (type == (uint16_t)PROTO_COMP_ACCOUNT && sz >= 8) {
				memcpy(&got, bytes + off, sizeof got);
				if (got == account)
					return 1;
			}
			off += sz;
		}
	}
	return 0;
}

static void apply_quiet(const struct sim_ruleset *rs, void *image, uint64_t actor, uint16_t id)
{
	struct proto_action slot;

	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = actor;
	slot.action_id = id;
	rs->apply(image, &slot);
}

/* flush=on writes one STR5 file. An empty player inventory stays
 * in that file. flush=off still destroys the player and save
 * writes nothing. The live fixture is not the file under test.
 */
static void check_persist(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-flush-XXXXXX";
	char store_path[256];
	unsigned char *saved = NULL;
	size_t saved_n = 0;
	void *image = NULL;
	uint64_t nbytes = 0;
	const struct proto_map5_pub *self;
	const struct proto_map5_afford_actor *actor;
	int32_t x;
	int32_t y;
	int32_t nx;
	int32_t ny;
	uint64_t object_id;
	uint16_t step;

	expect(rs->set_persist != NULL && rs->save != NULL && rs->save_result != NULL,
	       "persist hooks");
	if (rs->set_persist == NULL || rs->save == NULL)
		return;
	expect(mkdtemp(dir) != NULL, "persist dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "copy store");
		goto done;
	}
	rs->set_persist(1);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "persist load");
		goto done;
	}
	expect(rs->save(image, &saved, &saved_n) == 0 && saved == NULL, "clean save");
	apply_quiet(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER);
	self = pub_account(image, ACCOUNT);
	expect(self != NULL && self->designation_id == 30 &&
		       self->object_id == PROTO_PLAYER_OBJECT_BASE + ACCOUNT,
	       "entered player");
	if (self == NULL)
		goto done;
	x = self->x;
	y = self->y;
	object_id = self->object_id;
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL && saved_n > 0, "save");
	expect(obj_has_account(saved, saved_n, ACCOUNT), "account component");
	expect(saved_terrain(saved, saved_n, 2, 0) == 2, "entity change still stores cells");
	expect(same_store_generation(saved, saved_n), "both sections share a generation");
	expect(spit(store_path, saved, saved_n) == 0, "write store");
	free(saved);
	saved = NULL;
	free(image);
	image = NULL;
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "reload");
		goto done;
	}
	self = pub_account(image, ACCOUNT);
	expect(self != NULL && self->x == x && self->y == y && self->object_id == object_id &&
		       self->designation_id == 30 && self->account_id == ACCOUNT &&
		       self->inventory_cap == 8 && self->inventory_count == 0,
	       "same player reloaded");
	apply_quiet(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_LEAVE);
	self = pub_account(image, ACCOUNT);
	expect(self != NULL && self->x == x && self->y == y && self->designation_id == 30,
	       "flush leave keeps the player");
	actor = NULL;
	{
		const struct proto_map5_affords *map = affords_of(image);
		uint32_t i;

		for (i = 0; i < map->actor_count && i < PROTO_MAP5_AFFORD_ACTORS; i++) {
			if (map->actors[i].actor_id == ACCOUNT) {
				actor = &map->actors[i];
				break;
			}
		}
	}
	expect(actor != NULL && actor->action_count > 0, "reloaded affordance");
	if (actor == NULL || actor->action_count == 0)
		goto done;
	step = actor->actions[0].action_id;
	nx = actor->actions[0].targets[0].x;
	ny = actor->actions[0].targets[0].y;
	apply_quiet(rs, image, ACCOUNT, step);
	self = pub_account(image, ACCOUNT);
	expect(self != NULL && self->x == nx && self->y == ny, "moved after reload");
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "save move");
	expect(spit(store_path, saved, saved_n) == 0, "write move");
	free(saved);
	saved = NULL;
	free(image);
	image = NULL;
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "reload move");
		goto done;
	}
	self = pub_account(image, ACCOUNT);
	expect(self != NULL && self->x == nx && self->y == ny && self->account_id == ACCOUNT,
	       "moved player reloaded");
	rs->set_persist(0);
	expect(rs->save(image, &saved, &saved_n) == 0 && saved == NULL, "flush off saves nothing");
	apply_quiet(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_LEAVE);
	expect(pub_account(image, ACCOUNT) == NULL, "flush off leave destroys");
	expect(rs->save(image, &saved, &saved_n) == 0 && saved == NULL, "destroy is not written");
done:
	rs->set_persist(0);
	free(saved);
	free(image);
	unlink(store_path);
	rmdir(dir);
}

int ruleset5_test_release(void *image, uint64_t actor);
int ruleset5_test_set_qty(uint64_t object_id, int32_t qty);
int ruleset5_test_set_terrain(int32_t x, int32_t y, uint32_t terrain);
int ruleset5_test_give(uint64_t account, uint32_t kind, const char *name, uint16_t name_len,
		       int32_t qty, uint64_t *out_id);
int ruleset5_test_place(uint32_t kind, const char *name, uint16_t name_len, int32_t x, int32_t y,
			int32_t qty, int32_t cap, uint64_t *out_id);
int ruleset5_test_churn_ids(void);
int ruleset5_test_set_actor_limit(uint32_t limit);

static uint32_t image_terrain(const void *image, int32_t x, int32_t y)
{
	const struct proto_map_chunk *chunk = image;
	const struct proto_map5_cell *cells;
	uint32_t i;

	if (chunk == NULL)
		return 0;
	cells = (const struct proto_map5_cell *)(chunk + 1);
	for (i = 0; i < chunk->cell_count; i++) {
		if (cells[i].x == x && cells[i].y == y)
			return cells[i].terrain_id;
	}
	return 0;
}

static uint32_t saved_terrain(const unsigned char *bytes, size_t n, int32_t x, int32_t y)
{
	struct proto_map5_chunk hdr;
	const struct proto_map5_cell *cells;
	uint32_t i;

	if (as_section(bytes, n, (uint16_t)PROTO_STORE5_CELLS, &bytes, &n) != 0)
		return 0;
	if (n < sizeof hdr)
		return 0;
	memcpy(&hdr, bytes, sizeof hdr);
	if (hdr.magic != PROTO_MAP5_MAGIC || hdr.version != PROTO_MAP5_VERSION ||
	    hdr.objects_reserved != 0)
		return 0;
	if (n != sizeof hdr + (size_t)hdr.cell_count * sizeof *cells)
		return 0;
	cells = (const struct proto_map5_cell *)(bytes + sizeof hdr);
	for (i = 0; i < hdr.cell_count; i++) {
		if (cells[i].x == x && cells[i].y == y)
			return cells[i].terrain_id;
	}
	return 0;
}

static int entity_count_of(const unsigned char *bytes, size_t n, uint32_t *count)
{
	struct proto_obj5_chunk hdr;

	if (as_section(bytes, n, (uint16_t)PROTO_STORE5_ENTITIES, &bytes, &n) != 0)
		return -1;
	if (n < sizeof hdr)
		return -1;
	memcpy(&hdr, bytes, sizeof hdr);
	if (hdr.magic != PROTO_OBJ5_MAGIC || hdr.version != PROTO_OBJ5_VERSION)
		return -1;
	*count = hdr.entity_count;
	return 0;
}

/* flush=on writes a changed cell into the same STR5 file as the entities. */
static void check_cells(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-cells-XXXXXX";
	char store_path[256];
	unsigned char *saved = NULL;
	size_t saved_n = 0;
	void *image = NULL;
	uint64_t nbytes = 0;
	uint32_t ents = 0;

	expect(rs->save != NULL && rs->set_persist != NULL, "store hooks");
	if (rs->save == NULL || rs->set_persist == NULL)
		return;
	if (mkdtemp(dir) == NULL) {
		expect(0, "cells dir");
		return;
	}
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "copy store");
		goto done;
	}
	rs->set_persist(1);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "store load");
		goto done;
	}
	expect(image_terrain(image, 2, 0) == 2, "coast");
	expect(ruleset5_test_set_terrain(2, 0, 4) == 0, "edit cell");
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "save store");
	expect(saved_terrain(saved, saved_n, 2, 0) == 4, "saved terrain");
	expect(entity_count_of(saved, saved_n, &ents) == 0 && ents >= 2, "cell change keeps entities");
	expect(spit(store_path, saved, saved_n) == 0, "write store");
	free(saved);
	saved = NULL;
	free(image);
	image = NULL;
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "reload store");
		goto done;
	}
	expect(image_terrain(image, 2, 0) == 4, "reloaded terrain");
	expect(rs->save(image, &saved, &saved_n) == 0 && saved == NULL, "clean store");
done:
	rs->set_persist(0);
	free(saved);
	free(image);
	unlink(store_path);
	rmdir(dir);
}

static int cheby(int ax, int ay, int bx, int by)
{
	int dx = ax > bx ? ax - bx : bx - ax;
	int dy = ay > by ? ay - by : by - ay;

	return dx > dy ? dx : dy;
}

static int cell_has_away(const uint32_t t[SIDE][SIDE], int x, int y, int tx, int ty)
{
	static const int dx[4] = {0, -1, 0, 1};
	static const int dy[4] = {1, 0, -1, 0};
	int k;

	for (k = 0; k < 4; k++) {
		int nx = x + dx[k];
		int ny = y + dy[k];

		if (can_enter(t, nx, ny) && cheby(nx, ny, tx, ty) > 1)
			return 1;
	}
	return 0;
}

static const struct proto_map5_afford_action *afford_act(const struct proto_map_chunk *image,
							uint64_t actor, uint16_t id)
{
	const struct proto_map5_afford_actor *who = afford_actor(image, actor);
	uint32_t i;

	if (who == NULL || who->action_count > PROTO_MAP5_AFFORD_ACTIONS)
		return NULL;
	for (i = 0; i < who->action_count; i++) {
		if (who->actions[i].action_id == id)
			return &who->actions[i];
	}
	return NULL;
}

/* Stand on a diagonal neighbor that has a step back out of range. */
static int walk_beside(const struct sim_ruleset *rs, void *image, uint64_t actor, int tx, int ty)
{
	uint32_t terrain[SIDE][SIDE];
	const struct proto_map5_pub *self = pub_account(image, actor);
	uint16_t dirs[SIDE * SIDE];
	uint16_t best[SIDE * SIDE];
	int best_n = SIDE * SIDE + 1;
	int found = 0;
	int x;
	int y;
	int i;

	if (self == NULL)
		return 0;
	fill_terrain(image, terrain);
	fill_blocked(image, self->object_id);
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			int dx = x > tx ? x - tx : tx - x;
			int dy = y > ty ? y - ty : ty - y;
			int n;

			if (dx != 1 || dy != 1 || !can_enter(terrain, x, y))
				continue;
			if (!cell_has_away(terrain, x, y, tx, ty))
				continue;
			n = path_to(terrain, self->x, self->y, x, y, dirs, SIDE * SIDE);
			if (n < 0 || n >= best_n)
				continue;
			best_n = n;
			found = 1;
			if (n > 0)
				memcpy(best, dirs, (size_t)n * sizeof best[0]);
		}
	}
	if (!found)
		return 0;
	for (i = 0; i < best_n; i++)
		play(rs, image, actor, best[i], 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(image, actor);
	return self != NULL && cheby(self->x, self->y, tx, ty) == 1 && self->x != tx &&
	       self->y != ty;
}

static int away_dir(const struct proto_map_chunk *image, uint64_t actor, int tx, int ty,
		    uint16_t *dir)
{
	const struct proto_map5_afford_actor *who = afford_actor(image, actor);
	uint32_t i;

	if (who == NULL || who->action_count > PROTO_MAP5_AFFORD_ACTIONS)
		return 0;
	for (i = 0; i < who->action_count; i++) {
		const struct proto_map5_afford_action *act = &who->actions[i];
		uint32_t t;

		if (act->action_id < (uint16_t)PROTO_ACTION_W ||
		    act->action_id > (uint16_t)PROTO_ACTION_D)
			continue;
		for (t = 0; t < act->target_count && t < PROTO_MAP5_AFFORD_TARGETS; t++) {
			if (act->targets[t].entity_id != 0)
				continue;
			if (cheby(act->targets[t].x, act->targets[t].y, tx, ty) > 1) {
				*dir = act->action_id;
				return 1;
			}
		}
	}
	return 0;
}

static void expect_result_target(const struct proto_map_chunk *image, uint64_t target)
{
	const struct proto_map5_tail *tail = tail_of(image);
	const struct proto_map5_result *row;

	if (tail->result_count < 1) {
		expect(0, "result present");
		return;
	}
	row = &results_of(image)[tail->result_count - 1u];
	expect(row->target_id == target, "result target");
}

static void check_cargo(const struct sim_ruleset *rs)
{
	unsigned char *store = NULL;
	size_t store_n = 0;
	struct timespec store_mt;
	void *image = NULL;
	uint64_t nbytes = 0;
	struct proto_map_chunk *chunk;
	const struct proto_map5_pub *deer;
	const struct proto_map5_pub *hall;
	const struct proto_map5_pub *self;
	const struct proto_map5_afford_action *act;
	uint32_t objects;
	uint32_t inv;
	int32_t qty;
	int32_t hall_qty;
	uint16_t step;

	expect(slurp(STORE_PATH, &store, &store_n, &store_mt) == 0, "cargo store");
	if (rs->load(STORE_PATH, &image, &nbytes) != 0) {
		expect(0, "cargo load");
		free(store);
		return;
	}
	chunk = image;
	ticks = 0;
	base_gen = chunk->generation;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	deer = pub_named(chunk, "deer");
	hall = pub_named(chunk, "hall");
	self = pub_account(chunk, ACCOUNT);
	expect(deer != NULL && hall != NULL && self != NULL, "cargo cast");
	if (deer == NULL || hall == NULL || self == NULL)
		goto done;
	expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST), "harvest far");
	expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT), "deposit far");
	objects = chunk->object_count;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
	     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	expect_result_target(chunk, deer->object_id);
	deer = pub_named(chunk, "deer");
	self = pub_account(chunk, ACCOUNT);
	expect(deer != NULL && deer->quantity == 5 && deer->x == 6 && deer->y == 3, "deer waits");
	expect(self != NULL && self->inventory_count == 0, "pack starts empty");
	expect(chunk->object_count == objects, "refused harvest adds nothing");

	expect(walk_beside(rs, image, ACCOUNT, 6, 3), "stand by the deer");
	deer = pub_named(chunk, "deer");
	self = pub_account(chunk, ACCOUNT);
	if (deer == NULL || self == NULL)
		goto done;
	expect(cheby(self->x, self->y, 6, 3) == 1 && self->x != 6 && self->y != 3, "diagonal");
	act = afford_act(chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST);
	expect(act != NULL && act->target_count == 1, "harvest listed");
	if (act != NULL)
		expect(act->targets[0].entity_id == deer->object_id && act->targets[0].x == 6 &&
			       act->targets[0].y == 3,
		       "harvest names the deer");
	expect(afford_act(chunk, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT) == NULL,
	       "deposit waits for the hall");
	expect(legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST), "legal harvest");

	objects = chunk->object_count;
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
		   (uint16_t)PROTO_RESULT_OK, 0);
	expect_result_target(chunk, deer->object_id);
	deer = pub_named(chunk, "deer");
	self = pub_account(chunk, ACCOUNT);
	expect(deer != NULL && deer->quantity == 4 && deer->x == 6 && deer->y == 3, "deer stays put");
	expect(self != NULL && self->inventory_count == 1, "meat in the pack");
	expect(chunk->object_count == objects, "meat has no position");
	expect(!wire_has_name(chunk, "meat"), "meat is omitted from the name table");
	expect(afford_act(chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST) != NULL,
	       "harvest stays listed until the tick closes");

	expect(away_dir(chunk, ACCOUNT, 6, 3, &step), "a step leaves range");
	apply_open(rs, image, ACCOUNT, step, 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL && cheby(self->x, self->y, 6, 3) > 1, "now out of range");
	deer = pub_named(chunk, "deer");
	if (deer == NULL || self == NULL)
		goto done;
	qty = deer->quantity;
	inv = self->inventory_count;
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
		   (uint16_t)PROTO_RESULT_OUT_OF_RANGE, 0);
	deer = pub_named(chunk, "deer");
	self = pub_account(chunk, ACCOUNT);
	expect(deer != NULL && deer->quantity == qty, "out of range keeps the deer");
	expect(self != NULL && self->inventory_count == inv, "out of range keeps the pack");
	close_tick(rs, image);
	expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST),
	       "rebuild drops the far deer");

	expect(walk_beside(rs, image, ACCOUNT, 6, 3), "back to the deer");
	deer = pub_named(chunk, "deer");
	while (deer != NULL && deer->quantity > 1) {
		int32_t before = deer->quantity;

		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
		     (uint16_t)PROTO_RESULT_OK, 0);
		deer = pub_named(chunk, "deer");
		if (deer == NULL || deer->quantity != before - 1)
			break;
	}
	expect(deer != NULL && deer->quantity == 1 && deer->x == 6 && deer->y == 3, "one remaining");
	if (deer == NULL)
		goto done;
	self = pub_account(chunk, ACCOUNT);
	inv = self != NULL ? self->inventory_count : 0;
	{
		uint64_t deer_id = deer->object_id;

		expect(ruleset5_test_set_qty(deer_id, 0) == 0, "empty the deer");
		apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer_id,
			   (uint16_t)PROTO_RESULT_EMPTY, 0);
		deer = pub_named(chunk, "deer");
		self = pub_account(chunk, ACCOUNT);
		expect(deer != NULL && deer->quantity == 0 && deer->x == 6 && deer->y == 3,
		       "empty harvest changes nothing");
		expect(self != NULL && self->inventory_count == inv, "empty harvest adds nothing");
		close_tick(rs, image);
		expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST),
		       "empty deer unlisted");
		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer_id,
		     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		deer = pub_named(chunk, "deer");
		expect(deer != NULL && deer->quantity == 0 && chunk->object_count == objects,
		       "deer remains published");

		expect(ruleset5_test_set_qty(deer_id, 1) == 0, "one unit left");
		close_tick(rs, image);
		expect(legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST),
		       "last unit is offered");
		apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer_id,
			   (uint16_t)PROTO_RESULT_OK, 0);
		self = pub_account(chunk, ACCOUNT);
		expect(pub_named(chunk, "deer") == NULL && pub_id(chunk, deer_id) == NULL,
		       "last harvest removes the deer");
		expect(self != NULL && self->inventory_count == inv + 1u, "last meat taken");
		expect(chunk->object_count == objects - 1u, "deer left the object list");
		inv = self != NULL ? self->inventory_count : 0;
		apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer_id,
			   (uint16_t)PROTO_RESULT_NO_TARGET, 0);
		self = pub_account(chunk, ACCOUNT);
		expect(self != NULL && self->inventory_count == inv && pub_named(chunk, "deer") == NULL,
		       "missing deer adds nothing");
	}

	expect(walk_beside(rs, image, ACCOUNT, 2, 4), "stand by the hall");
	hall = pub_named(chunk, "hall");
	self = pub_account(chunk, ACCOUNT);
	if (hall == NULL || self == NULL)
		goto done;
	expect(self->inventory_count > 0, "carrying meat");
	{
		const struct proto_map5_cargo_pack *pack = pack_of(chunk, ACCOUNT);

		act = afford_act(chunk, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT);
		expect(pack != NULL && pack->count == self->inventory_count && act != NULL &&
			       act->target_count == pack->count,
		       "deposit listed");
		if (pack != NULL && act != NULL) {
			uint32_t t;

			for (t = 0; t < pack->count && t < act->target_count; t++)
				expect(act->targets[t].entity_id == pack->items[t].object_id &&
					       act->targets[t].x == hall->x &&
					       act->targets[t].y == hall->y,
				       "deposit names the item");
		}
	}
	expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST),
	       "empty deer is not a harvest");
	{
		uint64_t planted = 0;

		expect(ruleset5_test_place(10, "deer", 4, 6, 3, 5, 0, &planted) == 0,
		       "restore the deer");
		close_tick(rs, image);
		deer = pub_named(chunk, "deer");
		expect(deer != NULL && deer->object_id == planted && deer->x == 6 && deer->y == 3 &&
			       deer->quantity == 5,
		       "deer is back");
	}
	objects = chunk->object_count;
	while (self != NULL && self->inventory_count > 1u) {
		const struct proto_map5_cargo_pack *pack = pack_of(chunk, ACCOUNT);
		uint64_t id;
		uint64_t next;
		uint32_t before;

		if (pack == NULL || pack->count < 2)
			break;
		id = pack->items[0].object_id;
		next = pack->items[1].object_id;
		before = self->inventory_count;
		hall_qty = hall->quantity;
		inv = hall->inventory_count;
		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, id,
		     (uint16_t)PROTO_RESULT_OK, 0);
		expect_result_target(chunk, id);
		hall = pub_named(chunk, "hall");
		self = pub_account(chunk, ACCOUNT);
		pack = pack_of(chunk, ACCOUNT);
		if (self == NULL || hall == NULL || pack == NULL || self->inventory_count >= before)
			break;
		expect(pack->items[0].object_id == next, "deposit shifts the pack");
		expect(hall->quantity == hall_qty + 1 && hall->inventory_count == inv + 1u,
		       "hall takes one");
	}
	expect(self != NULL && self->inventory_count == 1u, "one meat left to deposit");
	if (self == NULL || hall == NULL)
		goto done;
	{
		const struct proto_map5_cargo_pack *pack = pack_of(chunk, ACCOUNT);
		uint64_t id;

		expect(pack != NULL && pack->count == 1, "last item is index 0");
		if (pack == NULL || pack->count != 1)
			goto done;
		id = pack->items[0].object_id;
		hall_qty = hall->quantity;
		inv = hall->inventory_count;
		apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, id,
			   (uint16_t)PROTO_RESULT_OK, 0);
		expect_result_target(chunk, id);
		hall = pub_named(chunk, "hall");
		self = pub_account(chunk, ACCOUNT);
		pack = pack_of(chunk, ACCOUNT);
		expect(self != NULL && self->inventory_count == 0, "pack emptied");
		expect(pack != NULL && pack->count == 0 && pack->cap == PROTO_MAP5_CARGO_CAP &&
			       pack->account_id == ACCOUNT,
		       "empty cargo section");
		expect(hall != NULL && hall->quantity == hall_qty + 1 &&
			       hall->inventory_count == inv + 1u,
		       "hall takes the last");
		apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, id,
			   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		self = pub_account(chunk, ACCOUNT);
		hall = pub_named(chunk, "hall");
		pack = pack_of(chunk, ACCOUNT);
		expect(self != NULL && self->inventory_count == 0, "empty deposit keeps the pack");
		expect(pack != NULL && pack->count == 0, "removed id stays out");
		expect(hall != NULL && hall->quantity == 5 && hall->inventory_count == 5u,
		       "five meat stored");
		close_tick(rs, image);
		expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT),
		       "empty pack unlists deposit");
		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, id,
		     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	}

	deer = pub_named(chunk, "deer");
	expect(deer != NULL && ruleset5_test_set_qty(deer->object_id, 20) == 0, "restock");
	expect(walk_beside(rs, image, ACCOUNT, 6, 3), "stand by the restocked deer");
	deer = pub_named(chunk, "deer");
	self = pub_account(chunk, ACCOUNT);
	if (deer == NULL || self == NULL)
		goto done;
	while (self->inventory_count < 7u) {
		uint32_t before = self->inventory_count;

		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
		     (uint16_t)PROTO_RESULT_OK, 0);
		self = pub_account(chunk, ACCOUNT);
		deer = pub_named(chunk, "deer");
		if (self == NULL || deer == NULL || self->inventory_count != before + 1u)
			break;
	}
	expect(self != NULL && self->inventory_count == 7u, "pack almost full");
	if (self == NULL || deer == NULL)
		goto done;
	qty = deer->quantity;
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
		   (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	deer = pub_named(chunk, "deer");
	expect(self != NULL && self->inventory_count == 8u, "pack full");
	expect(deer != NULL && deer->quantity == qty - 1, "eighth meat");
	qty = deer != NULL ? deer->quantity : -1;
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
		   (uint16_t)PROTO_RESULT_FULL, 0);
	self = pub_account(chunk, ACCOUNT);
	deer = pub_named(chunk, "deer");
	expect(self != NULL && self->inventory_count == 8u, "full harvest keeps the pack");
	expect(deer != NULL && deer->quantity == qty && deer->x == 6 && deer->y == 3,
	       "full harvest keeps the deer");
	close_tick(rs, image);
	expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST),
	       "a full pack unlists harvest");
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
	     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);

	expect(walk_beside(rs, image, ACCOUNT, 2, 4), "return to the hall");
	hall = pub_named(chunk, "hall");
	expect(hall != NULL && ruleset5_test_set_qty(hall->object_id, 99) == 0, "fill the hall");
	close_tick(rs, image);
	hall = pub_named(chunk, "hall");
	self = pub_account(chunk, ACCOUNT);
	act = afford_act(chunk, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT);
	expect(hall != NULL && hall->quantity == 99 && act != NULL, "one more fits");
	if (hall == NULL || self == NULL)
		goto done;
	{
		const struct proto_map5_cargo_pack *pack = pack_of(chunk, ACCOUNT);
		uint64_t id0;
		uint64_t id1;

		expect(pack != NULL && pack->count >= 2 && act->target_count == pack->count,
		       "full pack is listed");
		if (pack == NULL || pack->count < 2)
			goto done;
		id0 = pack->items[0].object_id;
		id1 = pack->items[1].object_id;
		apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, id0,
			   (uint16_t)PROTO_RESULT_OK, 0);
		expect_result_target(chunk, id0);
		hall = pub_named(chunk, "hall");
		self = pub_account(chunk, ACCOUNT);
		pack = pack_of(chunk, ACCOUNT);
		expect(hall != NULL && hall->quantity == 100, "hall reaches capacity");
		expect(self != NULL && self->inventory_count == 7u, "one deposited from a full pack");
		expect(pack != NULL && pack->count == 7 && pack->items[0].object_id == id1,
		       "next item is the new index 0");
		apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, id1,
			   (uint16_t)PROTO_RESULT_FULL, 0);
		hall = pub_named(chunk, "hall");
		self = pub_account(chunk, ACCOUNT);
		pack = pack_of(chunk, ACCOUNT);
		expect(hall != NULL && hall->quantity == 100 && hall->x == 2 && hall->y == 4,
		       "full deposit keeps the hall");
		expect(self != NULL && self->inventory_count == 7u, "full deposit keeps the pack");
		expect(pack != NULL && pack->items[0].object_id == id1, "full deposit keeps the id");
		apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, id0,
			   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		close_tick(rs, image);
		expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT),
		       "a full hall unlists deposit");
		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, id1,
		     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	}
	expect(chunk->object_count == objects, "contained items stay off the object list");
done:
	free(image);
	expect(same_bytes(STORE_PATH, store, store_n, store_mt), "cargo leaves the store");
	free(store);
}

struct obj_got {
	uint64_t id;
	int pos;
	int kind_set;
	uint32_t kind;
	uint16_t name_len;
	char name[PROTO_MAP5_NAME_MAX];
	int qty_set;
	int32_t qty;
	uint32_t inv_n;
	uint64_t inv[8];
	int account_set;
	uint64_t account;
};

static int obj_scan(const unsigned char *bytes, size_t n, struct obj_got *out, uint32_t cap,
		    uint32_t *count)
{
	struct proto_obj5_chunk hdr;
	size_t off;
	uint32_t e;
	uint32_t nout = 0;

	if (count != NULL)
		*count = 0;
	if (as_section(bytes, n, (uint16_t)PROTO_STORE5_ENTITIES, &bytes, &n) != 0)
		return -1;
	if (n < sizeof hdr)
		return -1;
	memcpy(&hdr, bytes, sizeof hdr);
	if (hdr.magic != PROTO_OBJ5_MAGIC || hdr.version != PROTO_OBJ5_VERSION)
		return -1;
	off = sizeof hdr;
	for (e = 0; e < hdr.entity_count; e++) {
		struct obj_got one;
		uint16_t comps;
		uint16_t i;
		uint64_t id;

		memset(&one, 0, sizeof one);
		if (off + PROTO_OBJ5_ENTITY_BYTES > n)
			return -1;
		memcpy(&id, bytes + off, sizeof id);
		memcpy(&comps, bytes + off + 8, sizeof comps);
		off += PROTO_OBJ5_ENTITY_BYTES;
		one.id = id;
		for (i = 0; i < comps; i++) {
			uint16_t type;
			uint16_t sz;

			if (off + sizeof(struct proto_comp_hdr) > n)
				return -1;
			memcpy(&type, bytes + off, sizeof type);
			memcpy(&sz, bytes + off + 2, sizeof sz);
			off += sizeof(struct proto_comp_hdr);
			if (off + sz > n)
				return -1;
			if (type == (uint16_t)PROTO_COMP_POSITION)
				one.pos = 1;
			else if (type == (uint16_t)PROTO_COMP_KIND && sz >= 4) {
				memcpy(&one.kind, bytes + off, sizeof one.kind);
				one.kind_set = 1;
			} else if (type == (uint16_t)PROTO_COMP_NAME && sz >= 2) {
				uint16_t len;

				memcpy(&len, bytes + off, sizeof len);
				if ((size_t)len + 2u > sz)
					len = sz > 2 ? (uint16_t)(sz - 2u) : 0;
				if (len > PROTO_MAP5_NAME_MAX)
					len = PROTO_MAP5_NAME_MAX;
				one.name_len = len;
				if (len != 0)
					memcpy(one.name, bytes + off + 2, len);
			} else if (type == (uint16_t)PROTO_COMP_QUANTITY && sz >= 4) {
				memcpy(&one.qty, bytes + off, sizeof one.qty);
				one.qty_set = 1;
			} else if (type == (uint16_t)PROTO_COMP_ACCOUNT && sz >= 8) {
				memcpy(&one.account, bytes + off, sizeof one.account);
				one.account_set = 1;
			} else if (type == (uint16_t)PROTO_COMP_INVENTORY && sz >= 4) {
				uint32_t ic;
				uint32_t k;

				memcpy(&ic, bytes + off, sizeof ic);
				if (ic > 8)
					ic = 8;
				one.inv_n = ic;
				for (k = 0; k < ic; k++) {
					if (4u + (k + 1u) * 8u > sz)
						break;
					memcpy(&one.inv[k], bytes + off + 4u + k * 8u, 8);
				}
			}
			off += sz;
		}
		if (nout < cap)
			out[nout++] = one;
	}
	if (count != NULL)
		*count = nout;
	return 0;
}

static struct obj_got *obj_id(struct obj_got *rows, uint32_t n, uint64_t id)
{
	uint32_t i;

	for (i = 0; i < n; i++) {
		if (rows[i].id == id)
			return &rows[i];
	}
	return NULL;
}

static int load_live(const struct sim_ruleset *rs, unsigned char **store, size_t *store_n,
		     struct timespec *store_mt, void **image)
{
	uint64_t nbytes = 0;

	*image = NULL;
	expect(slurp(STORE_PATH, store, store_n, store_mt) == 0, "live store");
	if (*store == NULL)
		return -1;
	if (rs->load(STORE_PATH, image, &nbytes) != 0) {
		expect(0, "live load");
		return -1;
	}
	expect(nbytes == proto_map5_image_bytes(100), "live image bytes");
	return 0;
}

static void check_kinds(const struct sim_ruleset *rs)
{
	unsigned char *store = NULL;
	size_t store_n = 0;
	struct timespec store_mt;
	void *image = NULL;
	struct proto_map_chunk *chunk;
	const struct proto_map5_pub *hall;
	const struct proto_map5_cargo_pack *pack;
	const struct proto_map5_afford_action *act;
	uint32_t objects = 0;
	uint64_t meat = 0;
	uint64_t hide = 0;
	uint64_t deer_id = 0;
	int32_t hall_qty;
	uint32_t hall_inv;

	rs->set_persist(0);
	if (load_live(rs, &store, &store_n, &store_mt, &image) != 0)
		goto done;
	chunk = image;
	ticks = 0;
	base_gen = chunk->generation;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	expect(walk_beside(rs, image, ACCOUNT, 6, 3), "kinds beside the deer");
	{
		const struct proto_map5_pub *deer = pub_named(chunk, "deer");

		expect(deer != NULL, "kinds deer");
		if (deer == NULL)
			goto done;
		deer_id = deer->object_id;
		objects = chunk->object_count;
		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer_id,
		     (uint16_t)PROTO_RESULT_OK, 0);
	}
	pack = pack_of(chunk, ACCOUNT);
	expect(pack != NULL && pack->count == 1 && pack->cap == 8 && pack->account_id == ACCOUNT,
	       "one meat packed");
	if (pack == NULL || pack->count != 1)
		goto done;
	meat = pack->items[0].object_id;
	expect(pack->items[0].designation_id == 11 && pack->items[0].quantity == 1 &&
		       cargo_name_is(&pack->items[0], "meat"),
	       "meat record");
	expect(ruleset5_test_give(ACCOUNT, 12, "hide", 4, 1, &hide) == 0, "give hide");
	close_tick(rs, image);
	pack = pack_of(chunk, ACCOUNT);
	expect(pack != NULL && pack->count == 2 && pack->items[0].object_id == meat &&
		       pack->items[1].object_id == hide,
	       "meat then hide");
	expect(pack != NULL && pack->items[1].designation_id == 12 && pack->items[1].quantity == 1 &&
		       cargo_name_is(&pack->items[1], "hide"),
	       "hide record");
	expect(chunk->object_count == objects, "carried items stay off the object list");
	expect(!wire_has_name(chunk, "meat") && !wire_has_name(chunk, "hide"),
	       "carried names stay off the table");
	expect(wire_has_name(chunk, "deer") && wire_has_name(chunk, "hall") &&
		       wire_has_name(chunk, "player"),
	       "positioned names stay");
	expect(walk_beside(rs, image, ACCOUNT, 2, 4), "kinds beside the hall");
	close_tick(rs, image);
	hall = pub_named(chunk, "hall");
	act = afford_act(chunk, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT);
	pack = pack_of(chunk, ACCOUNT);
	expect(hall != NULL && act != NULL && act->target_count == 2 && pack != NULL, "two targets");
	if (hall == NULL || act == NULL || pack == NULL || act->target_count != 2)
		goto done;
	expect(act->targets[0].entity_id == meat && act->targets[1].entity_id == hide &&
		       act->targets[0].x == 2 && act->targets[0].y == 4 && act->targets[1].x == 2 &&
		       act->targets[1].y == 4,
	       "targets are the pack");
	hall_qty = hall->quantity;
	hall_inv = hall->inventory_count;
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, hide,
		   (uint16_t)PROTO_RESULT_OK, 0);
	expect_result_target(chunk, hide);
	pack = pack_of(chunk, ACCOUNT);
	hall = pub_named(chunk, "hall");
	expect(pack != NULL && pack->count == 1 && pack->items[0].object_id == meat,
	       "hide leaves meat at index 0");
	expect(hall != NULL && hall->quantity == hall_qty + 1 && hall->inventory_count == hall_inv + 1u,
	       "hall takes the hide");
	expect(chunk->object_count == objects, "deposited hide stays contained");
	hall_qty = hall != NULL ? hall->quantity : 0;
	hall_inv = hall != NULL ? hall->inventory_count : 0;
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, hide,
		   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, deer_id,
		   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	pack = pack_of(chunk, ACCOUNT);
	hall = pub_named(chunk, "hall");
	expect(pack != NULL && pack->count == 1 && pack->items[0].object_id == meat,
	       "refused deposits keep the meat");
	expect(hall != NULL && hall->quantity == hall_qty && hall->inventory_count == hall_inv,
	       "refused deposits keep the hall");
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, meat,
		   (uint16_t)PROTO_RESULT_OK, 0);
	expect_result_target(chunk, meat);
	pack = pack_of(chunk, ACCOUNT);
	expect(pack != NULL && pack->count == 0 && pack->cap == 8 && pack->account_id == ACCOUNT,
	       "empty after the last deposit");
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, meat,
		   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	pack = pack_of(chunk, ACCOUNT);
	expect(pack != NULL && pack->count == 0, "second meat deposit is not empty");
done:
	free(image);
	expect(same_bytes(STORE_PATH, store, store_n, store_mt), "kinds leaves the store");
	free(store);
}

static void check_two_halls(const struct sim_ruleset *rs)
{
	unsigned char *store = NULL;
	size_t store_n = 0;
	struct timespec store_mt;
	void *image = NULL;
	struct proto_map_chunk *chunk;
	const struct proto_map5_pub *self;
	const struct proto_map5_pub *hall;
	const struct proto_map5_cargo_pack *pack;
	uint64_t carried = 0;
	uint64_t shed = 0;
	int sx = 0;
	int sy = 0;
	int x;
	int y;
	int placed = 0;

	rs->set_persist(0);
	if (load_live(rs, &store, &store_n, &store_mt, &image) != 0)
		goto done;
	chunk = image;
	ticks = 0;
	base_gen = chunk->generation;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	expect(ruleset5_test_give(ACCOUNT, 11, "meat", 4, 1, &carried) == 0, "two halls give");
	close_tick(rs, image);
	expect(walk_beside(rs, image, ACCOUNT, 2, 4), "two halls beside the hall");
	self = pub_account(chunk, ACCOUNT);
	hall = pub_named(chunk, "hall");
	expect(self != NULL && hall != NULL && hall->x == 2 && hall->y == 4, "hall stays");
	if (self == NULL || hall == NULL)
		goto done;
	for (y = self->y - 1; y <= self->y + 1 && !placed; y++) {
		for (x = self->x - 1; x <= self->x + 1; x++) {
			if (x == self->x && y == self->y)
				continue;
			if (x == 2 && y == 4)
				continue;
			if (x < 0 || y < 0 || x >= SIDE || y >= SIDE)
				continue;
			sx = x;
			sy = y;
			placed = 1;
			break;
		}
	}
	expect(placed, "shed cell");
	if (!placed)
		goto done;
	expect(ruleset5_test_place(20, "shed", 4, sx, sy, 0, 100, &shed) == 0, "place shed");
	close_tick(rs, image);
	hall = pub_named(chunk, "hall");
	expect(hall != NULL && hall->object_id != shed && hall->x == 2 && hall->y == 4,
	       "hall name stays unique");
	expect(afford_act(chunk, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT) == NULL,
	       "two halls list nothing");
	expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT),
	       "two halls omit deposit");
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, carried,
		   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	pack = pack_of(chunk, ACCOUNT);
	expect(pack != NULL && pack->count == 1 && pack->items[0].object_id == carried,
	       "two halls keep the item");
done:
	free(image);
	expect(same_bytes(STORE_PATH, store, store_n, store_mt), "two halls leaves the store");
	free(store);
}

static void check_pack_file(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-pack-XXXXXX";
	char store_path[256];
	unsigned char *saved = NULL;
	size_t saved_n = 0;
	void *image = NULL;
	uint64_t nbytes = 0;
	const struct proto_map5_cargo_pack *pack;
	const struct proto_map5_pub *hall;
	struct obj_got rows[32];
	uint32_t nrows = 0;
	uint64_t meat = 0;
	uint64_t hide = 0;
	struct obj_got *got;

	expect(rs->set_persist != NULL && rs->save != NULL, "pack save hooks");
	if (rs->set_persist == NULL || rs->save == NULL)
		return;
	expect(mkdtemp(dir) != NULL, "pack dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "pack copy store");
		goto done;
	}
	rs->set_persist(1);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "pack load");
		goto done;
	}
	ticks = 0;
	base_gen = ((struct proto_map_chunk *)image)->generation;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	expect(walk_beside(rs, image, ACCOUNT, 6, 3), "pack beside the deer");
	{
		const struct proto_map5_pub *deer = pub_named(image, "deer");

		expect(deer != NULL, "pack deer");
		if (deer == NULL)
			goto done;
		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
		     (uint16_t)PROTO_RESULT_OK, 0);
	}
	pack = pack_of(image, ACCOUNT);
	expect(pack != NULL && pack->count == 1, "pack meat");
	if (pack == NULL || pack->count != 1)
		goto done;
	meat = pack->items[0].object_id;
	expect(ruleset5_test_give(ACCOUNT, 12, "hide", 4, 1, &hide) == 0, "pack give hide");
	close_tick(rs, image);
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "pack save");
	expect(spit(store_path, saved, saved_n) == 0, "pack write");
	free(saved);
	saved = NULL;
	free(image);
	image = NULL;
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "pack reload");
		goto done;
	}
	ticks = 0;
	base_gen = ((struct proto_map_chunk *)image)->generation;
	pack = pack_of(image, ACCOUNT);
	expect(pack != NULL && pack->count == 2 && pack->items[0].object_id == meat &&
		       pack->items[1].object_id == hide && pack->items[0].designation_id == 11 &&
		       pack->items[1].designation_id == 12 && cargo_name_is(&pack->items[0], "meat") &&
		       cargo_name_is(&pack->items[1], "hide") && pack->items[0].quantity == 1 &&
		       pack->items[1].quantity == 1,
	       "reloaded pack");
	expect(walk_beside(rs, image, ACCOUNT, 2, 4), "pack beside the hall");
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, hide,
		   (uint16_t)PROTO_RESULT_OK, 0);
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "pack save deposit");
	expect(obj_scan(saved, saved_n, rows, 32, &nrows) == 0, "scan objects");
	hall = pub_named(image, "hall");
	got = hall != NULL ? obj_id(rows, nrows, hall->object_id) : NULL;
	expect(got != NULL && got->inv_n == 1 && got->inv[0] == hide, "hall inventory is the hide");
	got = obj_id(rows, nrows, hide);
	expect(got != NULL && !got->pos && got->kind_set && got->kind == 12 && got->qty_set &&
		       got->qty == 1 && got->name_len == 4 && memcmp(got->name, "hide", 4) == 0,
	       "hide stays in the file");
	expect(spit(store_path, saved, saved_n) == 0, "pack write deposit");
	free(saved);
	saved = NULL;
	free(image);
	image = NULL;
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "pack reload deposit");
		goto done;
	}
	pack = pack_of(image, ACCOUNT);
	expect(pack != NULL && pack->count == 1 && pack->items[0].object_id == meat,
	       "reloaded pack is the meat");
	ticks = 0;
	base_gen = ((struct proto_map_chunk *)image)->generation;
	expect(walk_beside(rs, image, ACCOUNT, 2, 4), "pack beside the hall again");
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, meat,
		   (uint16_t)PROTO_RESULT_OK, 0);
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "pack save empty");
	expect(spit(store_path, saved, saved_n) == 0, "pack write empty");
	free(saved);
	saved = NULL;
	free(image);
	image = NULL;
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "pack reload empty");
		goto done;
	}
	pack = pack_of(image, ACCOUNT);
	{
		const struct proto_map5_pub *self = pub_account(image, ACCOUNT);

		expect(pack != NULL && pack->count == 0 && pack->cap == 8, "empty pack reloaded");
		expect(self != NULL && self->inventory_cap == 8 && self->inventory_count == 0,
		       "empty inventory component reloaded");
	}
	rs->set_persist(0);
	expect(rs->save(image, &saved, &saved_n) == 0 && saved == NULL, "flush off saves nothing");
	apply_quiet(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_LEAVE);
	expect(pub_account(image, ACCOUNT) == NULL, "flush off leave destroys the player");
	expect(pack_of(image, ACCOUNT) == NULL, "flush off leave drops the pack");
done:
	rs->set_persist(0);
	free(saved);
	free(image);
	unlink(store_path);
	rmdir(dir);
}

static uint32_t count_named(const struct proto_map_chunk *image, const char *lit)
{
	const struct proto_map5_tail *tail = tail_of(image);
	const struct proto_map5_pub *pubs = pubs_of(image);
	size_t n = strlen(lit);
	uint32_t i;
	uint32_t count = 0;

	for (i = 0; i < tail->pub_count && i < PROTO_MAP5_OBJECT_CAP; i++) {
		if (pubs[i].name_len == n && memcmp(pubs[i].name, lit, n) == 0)
			count++;
	}
	return count;
}

static int wrap_store(const unsigned char *cells, size_t cells_n, const unsigned char *ents,
		      size_t ents_n, unsigned char **out, size_t *out_n)
{
	size_t ent_off;
	size_t total;
	unsigned char *buf;
	struct proto_store5_hdr hdr;
	struct proto_store5_section sec[2];

	if (cells == NULL || ents == NULL || out == NULL || out_n == NULL)
		return -1;
	if (cells_n > SIZE_MAX - 64u)
		return -1;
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

/* Copy the lab store to path. The file is already MAP5 version 6. */
static int copy_store(const char *path)
{
	unsigned char *buf = NULL;
	size_t n = 0;
	int rc;

	if (slurp(STORE_PATH, &buf, &n, NULL) != 0)
		return -1;
	rc = spit(path, buf, n);
	free(buf);
	return rc;
}

static void expect_writer_layout(const unsigned char *bytes, size_t n)
{
	const unsigned char *cells = NULL;
	const unsigned char *ents = NULL;
	size_t cells_n = 0;
	size_t ents_n = 0;
	struct proto_map5_chunk hdr;

	expect(n == 1840u, "writer size");
	expect(bytes != NULL &&
		       section_of(bytes, n, (uint16_t)PROTO_STORE5_CELLS, &cells, &cells_n) == 0 &&
		       cells == bytes + 64 && cells_n == 1632u,
	       "writer cells");
	expect(bytes != NULL &&
		       section_of(bytes, n, (uint16_t)PROTO_STORE5_ENTITIES, &ents, &ents_n) == 0 &&
		       ents == bytes + 1696 && ents_n == 144u,
	       "writer entities");
	if (cells == NULL || cells_n < sizeof hdr)
		return;
	memcpy(&hdr, cells, sizeof hdr);
	expect(hdr.magic == PROTO_MAP5_MAGIC && hdr.version == (uint16_t)PROTO_MAP5_VERSION &&
		       hdr.generation == 1 && hdr.cell_count == 100u && hdr.objects_reserved == 0,
	       "writer header");
}

/* The live store is one STR5 file: deer and hall, no account.
 * The lab file is MAP5 version 6. A save of that world keeps
 * that layout. The lab file itself is not rewritten.
 */
static void check_store(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-store-XXXXXX";
	char store_path[256];
	unsigned char *store = NULL;
	unsigned char *saved = NULL;
	const unsigned char *cells = NULL;
	const unsigned char *ents = NULL;
	size_t store_n = 0;
	size_t cells_n = 0;
	size_t ents_n = 0;
	size_t saved_n = 0;
	void *image = NULL;
	uint64_t nbytes = 0;
	struct proto_map5_chunk map_hdr;
	struct proto_obj5_chunk obj_hdr;
	struct obj_got rows[8];
	uint32_t nrows = 0;
	struct obj_got *deer_row;
	struct obj_got *hall_row;
	const struct proto_map5_pub *deer;
	const struct proto_map5_pub *hall;

	expect(mkdtemp(dir) != NULL, "store dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	expect(slurp(STORE_PATH, &store, &store_n, NULL) == 0, "read store");
	expect(store_n == 1840u, "store size");
	if (store == NULL || store_n != 1840u)
		goto done;
	expect(section_of(store, store_n, (uint16_t)PROTO_STORE5_CELLS, &cells, &cells_n) == 0 &&
		       cells == store + 64 && cells_n == 1632u,
	       "cells at 64");
	expect(section_of(store, store_n, (uint16_t)PROTO_STORE5_ENTITIES, &ents, &ents_n) == 0 &&
		       ents == store + 1696 && ents_n == 144,
	       "entities at 1696");
	if (cells == NULL || ents == NULL || cells_n < sizeof map_hdr || ents_n < sizeof obj_hdr)
		goto done;
	memcpy(&map_hdr, cells, sizeof map_hdr);
	memcpy(&obj_hdr, ents, sizeof obj_hdr);
	expect(map_hdr.version == (uint16_t)PROTO_MAP5_VERSION && map_hdr.generation == 1 &&
		       obj_hdr.generation == 1,
	       "generation 1");
	expect(obj_scan(store, store_n, rows, 8, &nrows) == 0 && nrows == 2, "two entities");
	deer_row = obj_id(rows, nrows, 1);
	hall_row = obj_id(rows, nrows, 2);
	expect(deer_row != NULL && deer_row->kind_set && deer_row->kind == 10 && deer_row->qty_set &&
		       deer_row->qty == 5 && !deer_row->account_set,
	       "deer row");
	expect(hall_row != NULL && hall_row->kind_set && hall_row->kind == 20 && hall_row->qty_set &&
		       hall_row->qty == 0 && !hall_row->account_set,
	       "hall row");
	if (copy_store(store_path) != 0) {
		expect(0, "copy store");
		goto done;
	}
	rs->set_persist(1);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "store load");
		goto done;
	}
	deer = pub_named(image, "deer");
	hall = pub_named(image, "hall");
	expect(deer != NULL && deer->quantity == 5 && hall != NULL && hall->quantity == 0 &&
		       hall->x == 2 && hall->y == 4 && deer->x == 6 && deer->y == 3,
	       "creation deer and hall");
	expect(((struct proto_map_chunk *)image)->generation == 1, "creation generation");
	expect(count_named(image, "deer") == 1, "one creation deer");
	expect(pub_account(image, 2) == NULL && pub_account(image, 3) == NULL &&
		       pub_account(image, 4) == NULL,
	       "no saved account");
	expect(ruleset5_test_set_terrain(2, 0, image_terrain(image, 2, 0)) == 0, "touch cell");
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "save layout");
	expect_writer_layout(saved, saved_n);
done:
	rs->set_persist(0);
	free(saved);
	free(image);
	free(store);
	unlink(store_path);
	rmdir(dir);
}

static void check_short(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-short-XXXXXX";
	char map_path[256];
	unsigned char stub[16];
	uint32_t magic = PROTO_STORE5_MAGIC;
	uint16_t version = (uint16_t)PROTO_STORE5_VERSION;
	uint16_t sections = 2;
	void *image = NULL;
	uint64_t nbytes = 0;

	expect(mkdtemp(dir) != NULL, "short dir");
	if (dir[0] == '\0')
		return;
	snprintf(map_path, sizeof map_path, "%s/grid.str", dir);
	memset(stub, 0, sizeof stub);
	memcpy(stub, &magic, sizeof magic);
	memcpy(stub + 4, &version, sizeof version);
	memcpy(stub + 6, &sections, sizeof sections);
	expect(spit(map_path, stub, sizeof stub) == 0, "write short store");
	expect(rs->load(map_path, &image, &nbytes) != 0 && image == NULL, "short store is refused");
	free(image);
	image = NULL;
	unlink(map_path);
	expect(rs->load(map_path, &image, &nbytes) != 0 && image == NULL, "missing store is refused");
	free(image);
	rmdir(dir);
}

/* Fill every id-table slot and every account-table slot, then one
 * more of each must still succeed. The actor cap refuses entry.
 */
static void check_tables(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-tables-XXXXXX";
	char store_path[256];
	void *image = NULL;
	uint64_t nbytes = 0;
	uint64_t account;
	char msg[64];

	expect(mkdtemp(dir) != NULL, "tables dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "tables copy store");
		goto done;
	}
	rs->set_persist(0);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "tables load");
		goto done;
	}
	ticks = 0;
	base_gen = ((struct proto_map_chunk *)image)->generation;
	expect(ruleset5_test_set_actor_limit(0) != 0, "actor limit rejects zero");
	expect(ruleset5_test_set_actor_limit(PROTO_MAP5_AFFORD_ACTORS + 1u) != 0,
	       "actor limit rejects past the array");
	expect(ruleset5_test_set_actor_limit(1) == 0, "actor limit one");
	play(rs, image, 1, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	play(rs, image, 2, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_FULL, 0);
	expect(pub_account(image, 2) == NULL, "a full enter adds no player");
	expect(pub_account(image, 1) != NULL, "the first player stays");
	expect(ruleset5_test_set_actor_limit(PROTO_MAP5_AFFORD_ACTORS) == 0, "actor limit restored");
	play(rs, image, 1, (uint16_t)PROTO_ACTION_LEAVE, 0, (uint16_t)PROTO_RESULT_OK, 0);
	expect(pub_account(image, 1) == NULL, "limit test leave");
	expect(ruleset5_test_churn_ids() == 0, "id table reuses a tomb");
	for (account = 1; account <= 128u; account++) {
		snprintf(msg, sizeof msg, "account %llu enters", (unsigned long long)account);
		play(rs, image, account, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
		expect(pub_account(image, account) != NULL, msg);
		snprintf(msg, sizeof msg, "account %llu leaves", (unsigned long long)account);
		play(rs, image, account, (uint16_t)PROTO_ACTION_LEAVE, 0, (uint16_t)PROTO_RESULT_OK, 0);
		expect(pub_account(image, account) == NULL, msg);
	}
	play(rs, image, 129, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	expect(pub_account(image, 129) != NULL, "account 129 enters after a full account table");
	play(rs, image, 129, (uint16_t)PROTO_ACTION_LEAVE, 0, (uint16_t)PROTO_RESULT_OK, 0);
done:
	ruleset5_test_set_actor_limit(PROTO_MAP5_AFFORD_ACTORS);
	if (rs->set_persist != NULL)
		rs->set_persist(0);
	free(image);
	unlink(store_path);
	rmdir(dir);
}

static void play_at(const struct sim_ruleset *rs, void *image, uint64_t actor, uint16_t id,
		   int32_t x, int32_t y, uint64_t target, uint16_t reserved0, uint16_t code,
		   uint64_t result_target, const char *what)
{
	struct proto_action slot;
	const struct proto_map_chunk *chunk = image;
	const struct proto_map5_tail *tail;
	const struct proto_map5_result *row;
	char msg[80];

	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = actor;
	slot.action_id = id;
	slot.x = x;
	slot.y = y;
	slot.target_id = target;
	if (id == (uint16_t)PROTO_ACTION_ENTER) {
		struct proto_enter entered;

		memset(&entered, 0, sizeof entered);
		entered.reserved0 = reserved0;
		ruleset5_note_enter(&entered);
	}
	rs->apply(image, &slot);
	close_tick(rs, image);
	tail = tail_of(chunk);
	snprintf(msg, sizeof msg, "%s code", what);
	if (tail->result_count < 1) {
		expect(0, msg);
		return;
	}
	row = &results_of(chunk)[tail->result_count - 1u];
	expect(row->result_code == code, msg);
	snprintf(msg, sizeof msg, "%s target", what);
	expect(row->target_id == result_target, msg);
}

static int cell_taken(const struct proto_map_chunk *image, int32_t x, int32_t y)
{
	const struct proto_map5_pub *pubs = pubs_of(image);
	uint32_t n = tail_of(image)->pub_count;
	uint32_t i;

	for (i = 0; i < n && i < PROTO_MAP5_OBJECT_CAP; i++) {
		if (pubs[i].x == x && pubs[i].y == y)
			return 1;
	}
	return 0;
}

static const struct proto_map5_pub *pub_cell(const struct proto_map_chunk *image, int32_t x,
					     int32_t y)
{
	const struct proto_map5_pub *pubs = pubs_of(image);
	uint32_t n = tail_of(image)->pub_count;
	uint32_t i;

	for (i = 0; i < n && i < PROTO_MAP5_OBJECT_CAP; i++) {
		if (pubs[i].x == x && pubs[i].y == y)
			return &pubs[i];
	}
	return NULL;
}

/* Game-master edits and ground items. The lab file is only copied. */
static void check_edit(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-edit-XXXXXX";
	char store_path[256];
	void *image = NULL;
	uint64_t nbytes = 0;
	const struct proto_map5_pub *self;
	const struct proto_map5_pub *body;
	const struct proto_map5_pub *made;
	const struct proto_map5_cargo_pack *pack;
	uint64_t meat = 0;
	int32_t px;
	int32_t py;
	int32_t cx = 0;
	int32_t cy = 0;
	int32_t hx = 0;
	int32_t hy = 0;
	int32_t dx = 0;
	int32_t dy = 0;
	int32_t tx = 0;
	int32_t ty = 0;
	int found;
	int y;
	int x;

	expect(mkdtemp(dir) != NULL, "edit dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "edit copy");
		goto done;
	}
	rs->set_persist(0);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "edit load");
		goto done;
	}
	ticks = 0;
	base_gen = ((struct proto_map_chunk *)image)->generation;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_PLAYER, (uint16_t)PROTO_RESULT_OK, 0, "member enter");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE), "member has no create");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_KICK), "member has no kick");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN), "member has no scan");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_GAME_MASTER, (uint16_t)PROTO_RESULT_OK, 0, "master enter");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE), "master create");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DESTROY), "master destroy");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_KICK), "master kick");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN), "master scan");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN), "master terrain");
	self = pub_account(image, ACCOUNT);
	expect(self != NULL, "master body");
	if (self == NULL)
		goto done;
	px = self->x;
	py = self->y;
	found = 0;
	for (y = 0; y < SIDE && !found; y++) {
		for (x = 0; x < SIDE; x++) {
			uint32_t terrain = image_terrain(image, x, y);

			if (terrain < PROTO_TERRAIN_COAST || terrain > PROTO_TERRAIN_FOREST)
				continue;
			if (cell_taken(image, x, y))
				continue;
			cx = x;
			cy = y;
			found = 1;
			break;
		}
	}
	expect(found, "empty walkable cell");
	if (!found)
		goto done;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE, 0, 0, 11,
		0, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 11, "bad kind");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE, 0, 0, 10u,
		0, (uint16_t)PROTO_RESULT_REJECTED, 10u, "create on water");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE, cx, cy, 10u,
		0, (uint16_t)PROTO_RESULT_OK, 10u, "create deer");
	made = pub_cell(image, cx, cy);
	expect(made != NULL && made->designation_id == 10 && made->quantity == 5 &&
		       made->capacity == 5 && made->object_id >= 1000ull,
	       "new deer");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE, cx, cy, 20u,
		0, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 20u, "create on the deer");
	found = 0;
	for (y = py - 1; y <= py + 1 && !found; y++) {
		for (x = px - 1; x <= px + 1; x++) {
			uint32_t terrain;

			if (x == px && y == py)
				continue;
			if (x < 0 || y < 0 || x >= SIDE || y >= SIDE)
				continue;
			terrain = image_terrain(image, x, y);
			if (terrain < PROTO_TERRAIN_COAST || terrain > PROTO_TERRAIN_FOREST)
				continue;
			if (cell_taken(image, x, y))
				continue;
			hx = x;
			hy = y;
			found = 1;
			break;
		}
	}
	expect(found, "hall cell beside the master");
	if (!found)
		goto done;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE, hx, hy, 20u,
		0, (uint16_t)PROTO_RESULT_OK, 20u, "create hall");
	made = pub_cell(image, hx, hy);
	expect(made != NULL && made->designation_id == 20 && made->quantity == 0 &&
		       made->capacity == 100,
	       "new hall");
	expect(ruleset5_test_give(ACCOUNT, 11, "meat", 4, 1, &meat) == 0, "edit give meat");
	close_tick(rs, image);
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, meat, 0,
		(uint16_t)PROTO_RESULT_OK, meat, "deposit into the new hall");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DESTROY, hx, hy, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "destroy hall");
	expect(pub_cell(image, hx, hy) == NULL, "hall cell is empty");
	pack = pack_of(image, ACCOUNT);
	expect(pack != NULL && pack->count == 0, "hall inventory went with the hall");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DESTROY, cx, cy, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "destroy deer");
	expect(pub_cell(image, cx, cy) == NULL, "deer cell is empty");
	expect(pub_named(image, "deer") != NULL, "lab deer remains");
	found = 0;
	for (y = 0; y < SIDE && !found; y++) {
		for (x = 0; x < SIDE; x++) {
			if (cell_taken(image, x, y))
				continue;
			if (image_terrain(image, x, y) == 0)
				continue;
			tx = x;
			ty = y;
			found = 1;
			break;
		}
	}
	expect(found, "terrain cell");
	if (found) {
		uint32_t was = image_terrain(image, tx, ty);

		play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN, tx, ty,
			PROTO_TERRAIN_MOUNTAIN, 0, (uint16_t)PROTO_RESULT_OK, PROTO_TERRAIN_MOUNTAIN,
			"terrain");
		expect(image_terrain(image, tx, ty) == PROTO_TERRAIN_MOUNTAIN, "cell is mountain");
		play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN, tx, ty, was, 0,
			(uint16_t)PROTO_RESULT_OK, was, "terrain restored");
		expect(image_terrain(image, tx, ty) == was, "cell restored");
	}
	expect(ruleset5_test_give(ACCOUNT, 11, "meat", 4, 1, &meat) == 0, "drop give");
	close_tick(rs, image);
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DROP), "drop listed");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DROP, px, py, meat, 0,
		(uint16_t)PROTO_RESULT_NOT_AFFORDED, meat, "drop on own cell");
	found = 0;
	for (y = py - 1; y <= py + 1 && !found; y++) {
		for (x = px - 1; x <= px + 1; x++) {
			if (x == px && y == py)
				continue;
			if (x < 0 || y < 0 || x >= SIDE || y >= SIDE)
				continue;
			if (image_terrain(image, x, y) == 0 || cell_taken(image, x, y))
				continue;
			dx = x;
			dy = y;
			found = 1;
			break;
		}
	}
	expect(found, "drop cell");
	if (!found)
		goto done;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DROP, dx, dy, meat, 0,
		(uint16_t)PROTO_RESULT_OK, meat, "drop meat");
	made = pub_cell(image, dx, dy);
	expect(made != NULL && made->object_id == meat && made->designation_id == 11, "meat on the cell");
	pack = pack_of(image, ACCOUNT);
	expect(pack != NULL && pack->count == 0, "drop emptied the pack");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PICKUP, dx, dy, meat, 0,
		(uint16_t)PROTO_RESULT_OK, meat, "pickup meat");
	expect(pub_cell(image, dx, dy) == NULL, "pickup clears the cell");
	pack = pack_of(image, ACCOUNT);
	expect(pack != NULL && pack->count == 1 && pack->items[0].object_id == meat, "meat is carried");
	play_at(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "second enter");
	body = pub_account(image, ACCOUNT2);
	expect(body != NULL, "second body");
	if (body == NULL)
		goto done;
	expect(!legal_has(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_DESTROY), "second is not master");
	play_at(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_DESTROY, cx, cy, 0, 0,
		(uint16_t)PROTO_RESULT_NOT_AFFORDED, 0, "member destroy");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_KICK, body->x, body->y, 0, 0,
		(uint16_t)PROTO_RESULT_OK, ACCOUNT2, "kick");
	expect(pub_account(image, ACCOUNT2) != NULL, "kick keeps the body");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DESTROY, body->x, body->y, 0, 0,
		(uint16_t)PROTO_RESULT_OK, ACCOUNT2, "destroy player");
	expect(pub_account(image, ACCOUNT2) == NULL, "destroyed player is gone");
	rs->set_persist(1);
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_LEAVE, 0, 0, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "master leave");
	expect(pub_account(image, ACCOUNT) != NULL, "flush keeps the body");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE), "leave clears the role");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_GAME_MASTER, (uint16_t)PROTO_RESULT_OK, 0, "master returns");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE), "return restores the role");
done:
	rs->set_persist(0);
	free(image);
	unlink(store_path);
	rmdir(dir);
}

/* pause=off offers nothing. pause=on offers it to a player.
 * pause=gm offers it to a game master. A paused tick keeps the
 * rest of that batch from moving. Kick, destroy, create, and
 * modify-terrain stay listed for a game master and still apply.
 * Pause alone leaves the store clean.
 */
static void check_pause(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-pause-XXXXXX";
	char store_path[256];
	void *image = NULL;
	uint64_t nbytes = 0;
	const struct proto_map_chunk *chunk;
	const struct proto_map5_pub *self;
	const struct proto_map5_pub *body;
	const struct proto_map5_pub *made;
	unsigned char *saved = NULL;
	size_t saved_n = 0;
	int32_t px = 0;
	int32_t py = 0;
	int32_t cx = 0;
	int32_t cy = 0;
	int32_t tx = 0;
	int32_t ty = 0;
	int found;
	int y;
	int x;

	expect(mkdtemp(dir) != NULL, "pause dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "pause copy");
		goto done;
	}
	rs->set_persist(0);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "pause load");
		goto done;
	}
	chunk = image;
	ticks = 0;
	base_gen = chunk->generation;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_PLAYER, (uint16_t)PROTO_RESULT_OK, 0, "pause member");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE), "off hides pause");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_UNPAUSE), "off hides unpause");
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE, 0,
	     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);

	rs->set_persist(2);
	close_tick(rs, image);
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE), "on offers pause");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_UNPAUSE), "running hides unpause");
	expect((chunk->flags & PROTO_MAP_PAUSED) == 0, "running cache");
	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL, "pause player");
	if (self == NULL)
		goto done;
	px = self->x;
	py = self->y;
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE, 0,
		   (uint16_t)PROTO_RESULT_OK, 0);
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_W, 0,
		   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	close_tick(rs, image);
	expect((chunk->flags & PROTO_MAP_PAUSED) != 0, "paused cache");
	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL && self->x == px && self->y == py, "paused move stays");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_UNPAUSE), "paused offers unpause");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE), "paused hides pause");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_W), "paused hides movement");
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_UNPAUSE, 0,
		   (uint16_t)PROTO_RESULT_OK, 0);
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_W, 0,
		   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	close_tick(rs, image);
	expect(chunk->flags == 0, "unpaused cache");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_W), "movement returns");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE), "pause returns");

	rs->set_persist(5);
	close_tick(rs, image);
	expect(chunk->flags == (uint32_t)PROTO_MAP_PAUSE_GM, "gm switch cache");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE), "member gm switch");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_GAME_MASTER, (uint16_t)PROTO_RESULT_OK, 0, "pause master");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE), "master gm switch");
	expect(rs->save(image, &saved, &saved_n) == 0, "clear before paused edit");
	free(saved);
	saved = NULL;
	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL, "master body");
	if (self == NULL)
		goto done;
	px = self->x;
	py = self->y;
	found = 0;
	for (y = 0; y < SIDE && !found; y++) {
		for (x = 0; x < SIDE; x++) {
			uint32_t terrain = image_terrain(image, x, y);

			if (terrain < PROTO_TERRAIN_COAST || terrain > PROTO_TERRAIN_FOREST)
				continue;
			if (cell_taken(image, x, y))
				continue;
			cx = x;
			cy = y;
			found = 1;
			break;
		}
	}
	expect(found, "empty walkable cell");
	if (!found)
		goto done;
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE, 0,
		   (uint16_t)PROTO_RESULT_OK, 0);
	apply_at_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE, cx, cy, 10u,
		      (uint16_t)PROTO_RESULT_OK, 0);
	apply_open(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_W, 0,
		   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	close_tick(rs, image);
	expect(chunk->flags == ((uint32_t)PROTO_MAP_PAUSED | (uint32_t)PROTO_MAP_PAUSE_GM),
	       "master paused");
	self = pub_account(chunk, ACCOUNT);
	made = pub_cell(image, cx, cy);
	expect(self != NULL && self->x == px && self->y == py, "paused master stays");
	expect(made != NULL && made->designation_id == 10, "paused create");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_KICK), "paused kick");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DESTROY), "paused destroy");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN), "paused scan");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE), "paused create listed");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN),
	       "paused terrain");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_W), "paused hides movement");
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "paused create dirties");
	free(saved);
	saved = NULL;
	play_at(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_PLAYER, (uint16_t)PROTO_RESULT_OK, 0, "enter while paused");
	expect(!legal_has(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_UNPAUSE), "member cannot unpause");
	expect(!legal_has(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_KICK), "member has no kick");
	expect(!legal_has(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_DESTROY), "member has no destroy");
	expect(!legal_has(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_SCAN), "member has no scan");
	expect(!legal_has(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_CREATE), "member has no create");
	expect(!legal_has(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN),
	       "member has no terrain");
	play(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_UNPAUSE, 0,
	     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	play(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_W, 0,
	     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	play_at(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_CREATE, cx, cy, 10u, 0,
		(uint16_t)PROTO_RESULT_NOT_AFFORDED, 10u, "member create");
	expect((chunk->flags & PROTO_MAP_PAUSED) != 0, "member left it paused");
	body = pub_account(image, ACCOUNT2);
	expect(body != NULL, "member body");
	if (body == NULL)
		goto done;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_KICK, body->x, body->y, 0, 0,
		(uint16_t)PROTO_RESULT_OK, ACCOUNT2, "paused kick");
	expect(pub_account(image, ACCOUNT2) != NULL, "kick keeps the body");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DESTROY, cx, cy, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "paused destroy");
	expect(pub_cell(image, cx, cy) == NULL, "paused deer is gone");
	found = 0;
	for (y = 0; y < SIDE && !found; y++) {
		for (x = 0; x < SIDE; x++) {
			uint32_t terrain = image_terrain(image, x, y);

			if (terrain == 0 || terrain == PROTO_TERRAIN_MOUNTAIN)
				continue;
			tx = x;
			ty = y;
			found = 1;
			break;
		}
	}
	expect(found, "terrain cell");
	if (found) {
		play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN, tx, ty,
			PROTO_TERRAIN_MOUNTAIN, 0, (uint16_t)PROTO_RESULT_OK, PROTO_TERRAIN_MOUNTAIN,
			"paused terrain");
		expect(image_terrain(image, tx, ty) == PROTO_TERRAIN_MOUNTAIN, "paused mountain");
	}
	expect((chunk->flags & PROTO_MAP_PAUSED) != 0, "edits left the tick paused");
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_UNPAUSE, 0, (uint16_t)PROTO_RESULT_OK, 0);
	expect(chunk->flags == (uint32_t)PROTO_MAP_PAUSE_GM, "master unpaused");

	rs->set_persist(1);
	expect(rs->save(image, &saved, &saved_n) == 0, "clear dirty");
	free(saved);
	saved = NULL;
	rs->set_persist(3);
	close_tick(rs, image);
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE, 0, (uint16_t)PROTO_RESULT_OK, 0);
	expect((chunk->flags & PROTO_MAP_PAUSED) != 0, "paused before save");
	expect(rs->save(image, &saved, &saved_n) == 0 && saved == NULL, "pause does not dirty the store");
done:
	rs->set_persist(0);
	free(saved);
	free(image);
	unlink(store_path);
	rmdir(dir);
}

static int entity_type(const unsigned char *bytes, size_t n, uint64_t id, uint16_t want,
		       unsigned char *payload, uint16_t payload_cap)
{
	struct proto_obj5_chunk hdr;
	size_t off;
	uint32_t e;

	if (as_section(bytes, n, (uint16_t)PROTO_STORE5_ENTITIES, &bytes, &n) != 0)
		return 0;
	if (n < sizeof hdr)
		return 0;
	memcpy(&hdr, bytes, sizeof hdr);
	off = sizeof hdr;
	for (e = 0; e < hdr.entity_count; e++) {
		uint64_t got;
		uint16_t comps;
		uint16_t i;

		if (off + PROTO_OBJ5_ENTITY_BYTES > n)
			return 0;
		memcpy(&got, bytes + off, sizeof got);
		memcpy(&comps, bytes + off + 8, sizeof comps);
		off += PROTO_OBJ5_ENTITY_BYTES;
		for (i = 0; i < comps; i++) {
			uint16_t type;
			uint16_t sz;

			if (off + sizeof(struct proto_comp_hdr) > n)
				return 0;
			memcpy(&type, bytes + off, sizeof type);
			memcpy(&sz, bytes + off + 2, sizeof sz);
			off += sizeof(struct proto_comp_hdr);
			if (off + sz > n)
				return 0;
			if (got == id && type == want) {
				if (payload != NULL && sz <= payload_cap)
					memcpy(payload, bytes + off, sz);
				return 1;
			}
			off += sz;
		}
	}
	return 0;
}

/* Spawn string, inert vitals, and the release stub. The lab file
 * is not written.
 */
static void check_agent(const struct sim_ruleset *rs)
{
	void *image = NULL;
	uint64_t nbytes = 0;
	struct proto_map_chunk *chunk;
	uint32_t terrain[SIDE][SIDE];
	struct proto_enter entered;
	char text[64];
	int fx = -1;
	int fy = -1;
	int sx = -1;
	int sy = -1;
	int nwalk = 0;
	int y;
	int x;
	const struct proto_map5_pub *self;
	const struct proto_map_object *body;
	const struct proto_map5_tail *tail;
	unsigned char *saved = NULL;
	size_t saved_n = 0;
	struct proto_comp_identity ident;
	int sn;

	if (rs->load(STORE_PATH, &image, &nbytes) != 0) {
		expect(0, "agent load");
		return;
	}
	chunk = image;
	base_gen = chunk->generation;
	ticks = 0;
	fill_terrain(chunk, terrain);
	fill_blocked(chunk, 0);
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			if (!can_enter(terrain, x, y))
				continue;
			nwalk++;
			if (nwalk == 1) {
				fx = x;
				fy = y;
			}
			if (nwalk == 2) {
				sx = x;
				sy = y;
			}
		}
	}
	expect(nwalk >= 2 && sx >= 0, "two walkable cells");
	memset(&entered, 0, sizeof entered);
	sn = snprintf(text, sizeof text, "x:%d y:%d", sx, sy);
	expect(sn > 0 && sn < (int)sizeof text, "spawn text");
	entered.spawn_len = (uint16_t)sn;
	memcpy(entered.spawn, text, (size_t)sn);
	entered.identity_kind = (uint16_t)PROTO_IDENTITY_AGENT;
	entered.actor_id = ACCOUNT;
	ruleset5_note_enter(&entered);
	rs->set_persist(1);
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	body = wire_object(chunk, PROTO_PLAYER_OBJECT_BASE + ACCOUNT);
	expect(self != NULL && self->x == sx && self->y == sy, "spawn string");
	expect(body != NULL && body->agent_mark == 1 && body->health == 100 &&
		       body->thirst == 0 && body->hunger == 0 && body->actor_id == ACCOUNT,
	       "entered vitals");
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "agent save");
	memset(&ident, 0, sizeof ident);
	expect(saved != NULL &&
		       entity_type(saved, saved_n, PROTO_PLAYER_OBJECT_BASE + ACCOUNT,
				   (uint16_t)PROTO_COMP_VITALS, NULL, 0) &&
		       entity_type(saved, saved_n, PROTO_PLAYER_OBJECT_BASE + ACCOUNT,
				   (uint16_t)PROTO_COMP_IDENTITY, (unsigned char *)&ident,
				   (uint16_t)sizeof ident),
	       "player components");
	expect(ident.kind == PROTO_IDENTITY_AGENT && ident.actor_id == ACCOUNT &&
		       ident.family_id == 0,
	       "identity kind");
	expect(saved != NULL &&
		       !entity_type(saved, saved_n, 1, (uint16_t)PROTO_COMP_VITALS, NULL, 0) &&
		       !entity_type(saved, saved_n, 1, (uint16_t)PROTO_COMP_IDENTITY, NULL, 0) &&
		       !entity_type(saved, saved_n, 2, (uint16_t)PROTO_COMP_VITALS, NULL, 0),
	       "deer and hall stay short");
	free(saved);
	saved = NULL;
	memset(&entered, 0, sizeof entered);
	memcpy(entered.spawn, "x:12 y:34", 9);
	entered.spawn_len = 9;
	entered.identity_kind = (uint16_t)PROTO_IDENTITY_PLAYER;
	entered.actor_id = ACCOUNT2;
	ruleset5_note_enter(&entered);
	play(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT2);
	expect(self != NULL && self->x == fx && self->y == fy, "bad spawn falls back");
	expect(ruleset5_test_release(image, ACCOUNT) == 0, "release keeps the body");
	body = wire_object(chunk, PROTO_PLAYER_OBJECT_BASE + ACCOUNT);
	expect(body != NULL && body->agent_mark == 0 && body->health == 0 &&
		       body->thirst == 0 && body->hunger == 0 && body->actor_id == 0 &&
		       body->designation_id == 30 && body->x == sx && body->y == sy,
	       "corpse is a non-agent");
	expect(pub_account(chunk, ACCOUNT) == NULL, "released account");
	tail = tail_of(chunk);
	expect(tail->result_count >= 1 &&
		       results_of(chunk)[tail->result_count - 1u].result_code ==
			       (uint16_t)PROTO_RESULT_RELEASED,
	       "release result");
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "corpse save");
	expect(saved != NULL &&
		       !entity_type(saved, saved_n, PROTO_PLAYER_OBJECT_BASE + ACCOUNT,
				    (uint16_t)PROTO_COMP_ACCOUNT, NULL, 0) &&
		       !entity_type(saved, saved_n, PROTO_PLAYER_OBJECT_BASE + ACCOUNT,
				    (uint16_t)PROTO_COMP_VITALS, NULL, 0) &&
		       !entity_type(saved, saved_n, PROTO_PLAYER_OBJECT_BASE + ACCOUNT,
				    (uint16_t)PROTO_COMP_IDENTITY, NULL, 0),
	       "corpse drops the agent components");
	free(saved);
	free(image);
	rs->set_persist(0);
}

#define LOG_CAP 32u

static struct sim_event log_rows[LOG_CAP];
static uint32_t log_n;

static void capture_log(const struct sim_event *ev)
{
	if (ev == NULL || log_n >= LOG_CAP)
		return;
	log_rows[log_n++] = *ev;
}

static int row_is(uint32_t i, uint16_t kind)
{
	return i < log_n && log_rows[i].kind == kind;
}

static int at_close(const struct sim_event *ev)
{
	return ev->sim_tick + 1u == ticks;
}

static uint16_t listed_step(const struct sim_ruleset *rs, const struct proto_map_chunk *image)
{
	static const uint16_t ids[4] = {
		PROTO_ACTION_W, PROTO_ACTION_A, PROTO_ACTION_S, PROTO_ACTION_D
	};
	uint32_t i;

	for (i = 0; i < 4u; i++) {
		if (legal_has(rs, image, ACCOUNT, ids[i]))
			return ids[i];
	}
	return 0;
}

static int open_neighbor(const struct proto_map_chunk *image, int32_t x, int32_t y, int32_t *ox,
			 int32_t *oy)
{
	static const int dx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
	static const int dy[8] = {0, 0, 1, -1, 1, -1, 1, -1};
	int k;

	for (k = 0; k < 8; k++) {
		int32_t nx = x + dx[k];
		int32_t ny = y + dy[k];
		uint32_t terrain = image_terrain(image, nx, ny);

		if (terrain < 2u || terrain > 4u)
			continue;
		if (cell_taken(image, nx, ny))
			continue;
		*ox = nx;
		*oy = ny;
		return 1;
	}
	return 0;
}

static void check_ranks(void)
{
	struct sim_event ev;

	expect(sim_event_rank((uint16_t)SIM_EVENT_WORLD_START) == 1, "rank start");
	expect(sim_event_rank((uint16_t)SIM_EVENT_SEASON) == 1, "rank season");
	expect(sim_event_rank((uint16_t)SIM_EVENT_ENTITY_CREATED) == 2, "rank created");
	expect(sim_event_rank((uint16_t)SIM_EVENT_TRACE_MODE) == 2, "rank trace mode");
	expect(sim_event_rank((uint16_t)SIM_EVENT_LOG_DROP) == 2, "rank drop");
	expect(sim_event_rank((uint16_t)SIM_EVENT_COMMAND_REJECTED) == 3, "rank rejected");
	expect(sim_event_rank((uint16_t)SIM_EVENT_COMMAND_ACCEPTED) == 4, "rank accepted");
	expect(sim_event_rank((uint16_t)SIM_EVENT_POSITION_SETTLED) == 5, "rank position");
	expect(sim_event_rank((uint16_t)SIM_EVENT_INVENTORY_CHANGE) == 6, "rank inventory");
	expect(sim_event_rank((uint16_t)SIM_EVENT_VITALS_CHANGE) == 7, "rank vitals");
	expect(sim_event_rank((uint16_t)SIM_EVENT_AFFORDANCE_REBUILT) == 8, "rank rebuilt");
	expect(sim_event_rank(0) == 0, "rank none");
	expect(sim_event_kind_name((uint16_t)SIM_EVENT_LOG_DROP) != NULL &&
		       strcmp(sim_event_kind_name((uint16_t)SIM_EVENT_LOG_DROP), "log_drop") == 0,
	       "name drop");
	expect(sim_event_kind_name((uint16_t)SIM_EVENT_COMMAND_ACCEPTED) != NULL &&
		       strcmp(sim_event_kind_name((uint16_t)SIM_EVENT_COMMAND_ACCEPTED),
			      "command_accepted") == 0,
	       "name accepted");
	expect(sim_event_kind_name(0) == NULL, "name none");
	expect(sim_event_is_control((uint16_t)SIM_EVENT_TRACE_MODE) == 1, "control mode");
	expect(sim_event_is_control((uint16_t)SIM_EVENT_TRACE_TARGET) == 1, "control target");
	expect(sim_event_is_control((uint16_t)SIM_EVENT_ENTITY_CREATED) == 0, "create is plain");
	memset(&ev, 0, sizeof ev);
	expect(sim_event_keep(NULL, SIM_TRACE_ALL, 0) == 0, "keep null");
	expect(sim_event_keep(&ev, SIM_TRACE_OFF, 7) == 0, "keep off");
	ev.have_actor = 1;
	ev.actor_id = ACCOUNT;
	expect(sim_event_keep(&ev, SIM_TRACE_ALL, 0) == 1, "keep all");
	expect(sim_event_keep(&ev, SIM_TRACE_ENTITY, ACCOUNT) == 1, "keep actor");
	expect(sim_event_keep(&ev, SIM_TRACE_ENTITY, 9) == 0, "keep miss");
	ev.have_target = 1;
	ev.target_id = 9;
	expect(sim_event_keep(&ev, SIM_TRACE_ENTITY, 9) == 1, "keep target");
	ev.have_entity = 1;
	ev.entity_id = 11;
	expect(sim_event_keep(&ev, SIM_TRACE_ENTITY, 11) == 1, "keep entity");
}

/* Trace off keeps the coarse create row. Trace on records the
 * command, the side effects, and the rebuild at the pre-increment
 * tick. The callback is cleared before return.
 */
static void check_log(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-log-XXXXXX";
	char store_path[256];
	void *image = NULL;
	uint64_t nbytes = 0;
	uint64_t deer_id = 0;
	const struct proto_map_chunk *chunk;
	const struct proto_map5_pub *self;
	int32_t px = 0;
	int32_t py = 0;
	int32_t dx = 0;
	int32_t dy = 0;
	uint32_t objects = 0;
	uint16_t step;
	uint64_t world_before;
	const struct proto_map5_tail *ver_tail;
	int ready = 0;

	check_ranks();
	store_path[0] = '\0';
	if (mkdtemp(dir) == NULL) {
		expect(0, "log dir");
		goto done;
	}
	ready = 1;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "log copy");
		goto done;
	}
	rs->set_persist(0);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "log load");
		goto done;
	}
	chunk = image;
	ticks = 0;
	base_gen = chunk->generation;
	ruleset5_set_log(capture_log);
	ruleset5_set_trace(0);
	log_n = 0;
	ver_tail = tail_of(chunk);
	world_before = ver_tail->world_version;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	ver_tail = tail_of(chunk);
	expect(log_n == 1 && row_is(0, (uint16_t)SIM_EVENT_ENTITY_CREATED) &&
		       log_rows[0].have_detail && strcmp(log_rows[0].detail, "enter") == 0 &&
		       log_rows[0].have_target_kind && log_rows[0].target_kind == 30u &&
		       at_close(&log_rows[0]),
	       "enter is the coarse row");
	expect(log_rows[0].world_version > world_before &&
		       log_rows[0].world_version == ver_tail->world_version,
	       "enter stamps world_version");
	log_n = 0;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, 0, (uint16_t)PROTO_RESULT_NOT_AFFORDED,
	     0);
	expect(log_n == 0, "silent harvest");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_MODE), "trace mode hidden");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_TARGET),
	       "trace target hidden");

	ruleset5_set_trace(1);
	close_tick(rs, image);
	log_n = 0;
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_MODE),
	       "member trace hidden");
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_MODE, 1,
	     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	expect(log_n == 2 && row_is(0, (uint16_t)SIM_EVENT_COMMAND_REJECTED) &&
		       log_rows[0].have_detail && strcmp(log_rows[0].detail, "not_afforded") == 0 &&
		       at_close(&log_rows[0]) && row_is(1, (uint16_t)SIM_EVENT_AFFORDANCE_REBUILT) &&
		       at_close(&log_rows[1]),
	       "member trace rejected");

	log_n = 0;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_GAME_MASTER, (uint16_t)PROTO_RESULT_OK, 0, "gm enter");
	expect(log_n == 2 && row_is(0, (uint16_t)SIM_EVENT_COMMAND_ACCEPTED) &&
		       log_rows[0].action_id == (uint16_t)PROTO_ACTION_ENTER &&
		       row_is(1, (uint16_t)SIM_EVENT_AFFORDANCE_REBUILT),
	       "gm enter is command only");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_MODE), "trace mode listed");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_TARGET),
	       "trace target listed");

	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL, "trace player");
	if (self == NULL)
		goto done;
	px = self->x;
	py = self->y;
	objects = chunk->object_count;
	log_n = 0;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_MODE, 2, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	expect(log_n == 3 && row_is(0, (uint16_t)SIM_EVENT_TRACE_MODE) && log_rows[0].have_detail &&
		       strcmp(log_rows[0].detail, "entity") == 0 && log_rows[0].target_id == 2 &&
		       row_is(1, (uint16_t)SIM_EVENT_COMMAND_ACCEPTED) &&
		       row_is(2, (uint16_t)SIM_EVENT_AFFORDANCE_REBUILT) &&
		       self != NULL && self->x == px && self->y == py &&
		       chunk->object_count == objects,
	       "mode entity leaves the world");
	log_n = 0;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_TARGET,
	     PROTO_PLAYER_OBJECT_BASE + ACCOUNT, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	expect(log_n == 3 && row_is(0, (uint16_t)SIM_EVENT_TRACE_TARGET) &&
		       log_rows[0].target_id == PROTO_PLAYER_OBJECT_BASE + ACCOUNT &&
		       log_rows[0].entity_id == PROTO_PLAYER_OBJECT_BASE + ACCOUNT &&
		       row_is(1, (uint16_t)SIM_EVENT_COMMAND_ACCEPTED) &&
		       self != NULL && self->x == px && self->y == py &&
		       chunk->object_count == objects,
	       "trace target leaves the world");

	log_n = 0;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_MODE, 9,
	     (uint16_t)PROTO_RESULT_REJECTED, 0);
	expect(log_n == 2 && row_is(0, (uint16_t)SIM_EVENT_COMMAND_REJECTED) &&
		       log_rows[0].have_detail && strcmp(log_rows[0].detail, "rejected") == 0 &&
		       !row_is(0, (uint16_t)SIM_EVENT_TRACE_MODE) &&
		       row_is(1, (uint16_t)SIM_EVENT_AFFORDANCE_REBUILT),
	       "bad mode has no control row");
	log_n = 0;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_TARGET, 0,
	     (uint16_t)PROTO_RESULT_REJECTED, 0);
	expect(log_n == 2 && row_is(0, (uint16_t)SIM_EVENT_COMMAND_REJECTED) &&
		       !row_is(0, (uint16_t)SIM_EVENT_TRACE_TARGET),
	       "zero target has no control row");

	step = listed_step(rs, chunk);
	expect(step != 0, "a step is listed");
	if (step != 0) {
		uint64_t clock_tick = 0;
		uint64_t clock_gen = 0;
		uint64_t tick_after = 0;
		uint64_t gen_after = 0;

		log_n = 0;
		ver_tail = tail_of(chunk);
		world_before = ver_tail->world_version;
		ruleset5_clock(&clock_tick, &clock_gen, NULL);
		play(rs, image, ACCOUNT, step, 0, (uint16_t)PROTO_RESULT_OK, 0);
		ver_tail = tail_of(chunk);
		ruleset5_clock(&tick_after, &gen_after, NULL);
		expect(log_n == 3 && row_is(0, (uint16_t)SIM_EVENT_POSITION_SETTLED) &&
			       log_rows[0].have_old && log_rows[0].have_new &&
			       row_is(1, (uint16_t)SIM_EVENT_COMMAND_ACCEPTED) &&
			       log_rows[1].action_id == step &&
			       row_is(2, (uint16_t)SIM_EVENT_AFFORDANCE_REBUILT) &&
			       at_close(&log_rows[2]),
		       "step settles then accepts");
		expect(log_rows[0].world_version == world_before &&
			       log_rows[2].world_version == world_before &&
			       log_rows[0].world_version == ver_tail->world_version,
		       "step leaves world_version");
		/* The row keeps the counters from the flush. Tick close
		 * has already published the next generation. */
		expect(log_rows[0].sim_tick == clock_tick &&
			       log_rows[0].generation == clock_gen &&
			       log_rows[1].generation == clock_gen &&
			       log_rows[2].generation == clock_gen &&
			       log_rows[2].sim_tick == clock_tick &&
			       tick_after == clock_tick + 1u &&
			       gen_after == clock_gen + 1u,
		       "step stamps generation from before the close");
	}

	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL && open_neighbor(chunk, self->x, self->y, &dx, &dy), "deer cell");
	if (self != NULL && open_neighbor(chunk, self->x, self->y, &dx, &dy)) {
		expect(ruleset5_test_place(10, "deer", 4, dx, dy, 5, 5, &deer_id) == 0, "place deer");
		close_tick(rs, image);
		log_n = 0;
		expect(legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST),
		       "harvest offered");
		ver_tail = tail_of(chunk);
		world_before = ver_tail->world_version;
		play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, deer_id,
		     (uint16_t)PROTO_RESULT_OK, 0);
		ver_tail = tail_of(chunk);
		expect(log_n == 4 && row_is(0, (uint16_t)SIM_EVENT_ENTITY_CREATED) &&
			       log_rows[0].have_detail && strcmp(log_rows[0].detail, "harvest") == 0 &&
			       log_rows[0].have_target_kind && log_rows[0].target_kind == 11u &&
			       row_is(1, (uint16_t)SIM_EVENT_INVENTORY_CHANGE) &&
			       log_rows[1].have_old && strcmp(log_rows[1].old_value, "5") == 0 &&
			       log_rows[1].have_new && strcmp(log_rows[1].new_value, "4") == 0 &&
			       log_rows[1].have_detail && strcmp(log_rows[1].detail, "harvest") == 0 &&
			       log_rows[1].target_id == deer_id &&
			       log_rows[1].have_target_kind && log_rows[1].target_kind == 10u &&
			       row_is(2, (uint16_t)SIM_EVENT_COMMAND_ACCEPTED) &&
			       row_is(3, (uint16_t)SIM_EVENT_AFFORDANCE_REBUILT),
		       "harvest rows");
		/* Meat create bumps once. Deer stock bumps again, so the
		 * inventory row is the counter the tail publishes. */
		expect(log_rows[0].world_version > world_before &&
			       log_rows[1].world_version > log_rows[0].world_version &&
			       log_rows[1].world_version == ver_tail->world_version &&
			       log_rows[3].world_version == ver_tail->world_version,
		       "harvest stamps world_version");
	}

	rs->set_persist(2);
	close_tick(rs, image);
	expect(legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE), "pause offered");
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE, 0, (uint16_t)PROTO_RESULT_OK, 0);
	expect((chunk->flags & PROTO_MAP_PAUSED) != 0, "tick paused");
	expect(legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_MODE),
	       "paused trace stays listed");
	expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_W), "paused hides movement");
	self = pub_account(chunk, ACCOUNT);
	if (self == NULL)
		goto done;
	px = self->x;
	py = self->y;
	objects = chunk->object_count;
	log_n = 0;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_MODE, 1, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	expect(log_n == 3 && row_is(0, (uint16_t)SIM_EVENT_TRACE_MODE) && log_rows[0].have_detail &&
		       strcmp(log_rows[0].detail, "on") == 0 &&
		       self != NULL && self->x == px && self->y == py &&
		       chunk->object_count == objects,
	       "paused trace applies");

	ruleset5_set_trace(0);
	close_tick(rs, image);
	expect(!legal_has(rs, chunk, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_MODE), "trace off hides");
	log_n = 0;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_TRACE_MODE, 1,
	     (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
	expect(log_n == 0, "trace off is silent");
	log_n = 0;
	expect(ruleset5_test_release(image, ACCOUNT) == 0, "release body");
	expect(log_n == 1 && row_is(0, (uint16_t)SIM_EVENT_ENTITY_RELEASED) &&
		       log_rows[0].have_detail && strcmp(log_rows[0].detail, "release") == 0 &&
		       log_rows[0].have_target_kind && log_rows[0].target_kind == 30u,
	       "release row");
done:
	ruleset5_set_log(NULL);
	ruleset5_set_trace(0);
	if (rs->set_persist != NULL)
		rs->set_persist(0);
	free(image);
	if (ready) {
		unlink(store_path);
		rmdir(dir);
	}
}

static int read_pipe(int fd, unsigned char **out, size_t *out_n, size_t cap)
{
	unsigned char *buf = NULL;
	size_t got = 0;

	*out = NULL;
	*out_n = 0;
	for (;;) {
		unsigned char tmp[4096];
		ssize_t r = read(fd, tmp, sizeof tmp);
		unsigned char *grown;

		if (r < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			return -1;
		}
		if (r == 0)
			break;
		if ((size_t)r > cap - got) {
			free(buf);
			return -1;
		}
		grown = realloc(buf, got + (size_t)r);
		if (grown == NULL) {
			free(buf);
			return -1;
		}
		buf = grown;
		memcpy(buf + got, tmp, (size_t)r);
		got += (size_t)r;
	}
	*out = buf;
	*out_n = got;
	return 0;
}

static int read_text(int fd, char *dst, size_t cap)
{
	size_t got = 0;

	if (cap == 0)
		return -1;
	while (got + 1 < cap) {
		ssize_t r = read(fd, dst + got, cap - 1u - got);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0) {
			dst[got] = '\0';
			return 0;
		}
		got += (size_t)r;
	}
	dst[cap - 1u] = '\0';
	for (;;) {
		char dump[64];
		ssize_t r = read(fd, dump, sizeof dump);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			return -1;
	}
}

static int capture_creator(char *const argv[], unsigned char **out, size_t *out_n, char *err,
			   size_t err_cap, int *status)
{
	int outp[2];
	int errp[2];
	pid_t pid;
	int wstatus = 0;

	*out = NULL;
	*out_n = 0;
	*status = -1;
	if (err_cap > 0)
		err[0] = '\0';
	if (pipe(outp) != 0)
		return -1;
	if (pipe(errp) != 0) {
		close(outp[0]);
		close(outp[1]);
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		close(outp[0]);
		close(outp[1]);
		close(errp[0]);
		close(errp[1]);
		return -1;
	}
	if (pid == 0) {
		if (dup2(outp[1], STDOUT_FILENO) < 0 || dup2(errp[1], STDERR_FILENO) < 0)
			_exit(127);
		close(outp[0]);
		close(outp[1]);
		close(errp[0]);
		close(errp[1]);
		execv(argv[0], argv);
		_exit(127);
	}
	close(outp[1]);
	close(errp[1]);
	if (read_pipe(outp[0], out, out_n, 1u << 20) != 0) {
		close(outp[0]);
		close(errp[0]);
		waitpid(pid, &wstatus, 0);
		return -1;
	}
	close(outp[0]);
	if (read_text(errp[0], err, err_cap) != 0) {
		close(errp[0]);
		waitpid(pid, &wstatus, 0);
		return -1;
	}
	close(errp[0]);
	if (waitpid(pid, &wstatus, 0) < 0)
		return -1;
	*status = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1;
	return 0;
}

static int creator_bytes(const char *seed, unsigned char **out, size_t *n)
{
	char *argv[4];
	char err[128];
	int status = -1;

	argv[0] = "build/map_creator";
	argv[1] = "--seed";
	argv[2] = (char *)seed;
	argv[3] = NULL;
	memset(err, 0, sizeof err);
	if (capture_creator(argv, out, n, err, sizeof err, &status) != 0)
		return -1;
	expect(status == 0 && err[0] == '\0' && *n > 0, "map_creator seed");
	return status == 0 && err[0] == '\0' ? 0 : -1;
}

static void expect_bad_creator(char *const argv[])
{
	unsigned char *out = NULL;
	size_t n = 0;
	char err[128];
	int status = -1;

	memset(err, 0, sizeof err);
	expect(capture_creator(argv, &out, &n, err, sizeof err, &status) == 0, "map_creator spawn");
	expect(n == 0, "map_creator bad stdout");
	expect(strcmp(err, "usage: map_creator --seed <uint64>\n") == 0, "map_creator usage");
	expect(status != 0, "map_creator bad status");
	free(out);
}

static int four_reach(const uint32_t t[SIDE][SIDE], int x0, int y0, int x1, int y1)
{
	unsigned char seen[SIDE][SIDE];
	int qx[SIDE * SIDE];
	int qy[SIDE * SIDE];
	int qh = 0;
	int qt = 0;
	static const int dx[4] = {-1, 1, 0, 0};
	static const int dy[4] = {0, 0, -1, 1};

	if (!walkable_at(t, x0, y0) || !walkable_at(t, x1, y1))
		return 0;
	memset(seen, 0, sizeof seen);
	qx[0] = x0;
	qy[0] = y0;
	qt = 1;
	seen[y0][x0] = 1;
	while (qh < qt) {
		int x = qx[qh];
		int y = qy[qh];
		int k;

		qh++;
		if (x == x1 && y == y1)
			return 1;
		for (k = 0; k < 4; k++) {
			int nx = x + dx[k];
			int ny = y + dy[k];

			if (!walkable_at(t, nx, ny) || seen[ny][nx])
				continue;
			seen[ny][nx] = 1;
			qx[qt] = nx;
			qy[qt] = ny;
			qt++;
		}
	}
	return 0;
}

static int one_walkable(const uint32_t t[SIDE][SIDE])
{
	unsigned char seen[SIDE][SIDE];
	int qx[SIDE * SIDE];
	int qy[SIDE * SIDE];
	int qh = 0;
	int qt = 0;
	int x;
	int y;
	int total = 0;
	int reached = 0;
	int sx = -1;
	int sy = -1;
	static const int dx[4] = {-1, 1, 0, 0};
	static const int dy[4] = {0, 0, -1, 1};

	memset(seen, 0, sizeof seen);
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			if (!walkable_at(t, x, y))
				continue;
			total++;
			if (sy < 0) {
				sy = y;
				sx = x;
			}
		}
	}
	if (total < 90 || sx < 0)
		return 0;
	qx[0] = sx;
	qy[0] = sy;
	qt = 1;
	seen[sy][sx] = 1;
	while (qh < qt) {
		int cx = qx[qh];
		int cy = qy[qh];
		int k;

		qh++;
		reached++;
		for (k = 0; k < 4; k++) {
			int nx = cx + dx[k];
			int ny = cy + dy[k];

			if (!walkable_at(t, nx, ny) || seen[ny][nx])
				continue;
			seen[ny][nx] = 1;
			qx[qt] = nx;
			qy[qt] = ny;
			qt++;
		}
	}
	return reached == total;
}

static const struct proto_map5_pub *pub_id(const struct proto_map_chunk *image, uint64_t id)
{
	const struct proto_map5_pub *pubs = pubs_of(image);
	uint32_t n = tail_of(image)->pub_count;
	uint32_t i;

	for (i = 0; i < n && i < PROTO_MAP5_OBJECT_CAP; i++) {
		if (pubs[i].object_id == id)
			return &pubs[i];
	}
	return NULL;
}

/* map_creator's defines choose the cast. The test checks the
 * contract: one hall, at least one deer, and one prepared agent
 * body. It does not pin object ids or AGENT_ID.
 */
static void check_map_creator(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-creator-XXXXXX";
	char store_path[256];
	char saved_path[256];
	unsigned char *a = NULL;
	unsigned char *b = NULL;
	unsigned char *zero_a = NULL;
	unsigned char *zero_b = NULL;
	unsigned char *saved = NULL;
	size_t a_n = 0;
	size_t b_n = 0;
	size_t zero_n = 0;
	size_t zero_b_n = 0;
	size_t saved_n = 0;
	void *image = NULL;
	uint64_t nbytes = 0;
	struct proto_map5_chunk file_hdr;
	struct proto_comp_identity ident;
	struct proto_comp_vitals vitals;
	uint32_t terrain[SIDE][SIDE];
	const struct proto_map_chunk *chunk;
	const struct proto_map_object *agent_w;
	const struct proto_map5_pub *hall;
	const struct proto_map5_pub *da;
	const struct proto_map5_pub *agent;
	uint64_t agent_oid = 0;
	uint64_t actor = 0;
	int hall_n = 0;
	int deer_n = 0;
	const struct proto_map5_pub *player;
	int32_t ax = 0;
	int32_t ay = 0;
	uint32_t touched;
	char *bad_none[] = {"build/map_creator", NULL};
	char *bad_flag[] = {"build/map_creator", "--seed", NULL};
	char *bad_sign[] = {"build/map_creator", "--seed", "-1", NULL};
	char *bad_extra[] = {"build/map_creator", "--seed", "1", "extra", NULL};
	char *bad_plus[] = {"build/map_creator", "--seed", "+1", NULL};
	char *bad_over[] = {"build/map_creator", "--seed", "18446744073709551616", NULL};
	int x;
	int y;
	int marks = 0;

	expect(creator_bytes("1", &a, &a_n) == 0 && creator_bytes("1", &b, &b_n) == 0 &&
		       a_n == b_n && a != NULL && memcmp(a, b, a_n) == 0,
	       "map_creator stable");
	expect(creator_bytes("0", &zero_a, &zero_n) == 0 &&
		       creator_bytes("0", &zero_b, &zero_b_n) == 0 && zero_n == zero_b_n &&
		       zero_a != NULL && memcmp(zero_a, zero_b, zero_n) == 0,
	       "map_creator seed 0");
	expect_bad_creator(bad_none);
	expect_bad_creator(bad_flag);
	expect_bad_creator(bad_sign);
	expect_bad_creator(bad_extra);
	expect_bad_creator(bad_plus);
	expect_bad_creator(bad_over);
	if (a == NULL || a_n < 64u + sizeof file_hdr) {
		expect(0, "map_creator image");
		goto done;
	}
	memcpy(&file_hdr, a + 64, sizeof file_hdr);
	expect(file_hdr.magic == PROTO_MAP5_MAGIC && file_hdr.version == (uint16_t)PROTO_MAP5_VERSION &&
		       file_hdr.generation == 1 && file_hdr.flags == 0 && file_hdr.cell_count == 100u &&
		       file_hdr.objects_reserved == 0,
	       "creator cells header");
	memset(&ident, 0, sizeof ident);
	memset(&vitals, 0, sizeof vitals);
	expect(mkdtemp(dir) != NULL, "creator dir");
	if (dir[0] == '\0')
		goto done;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	snprintf(saved_path, sizeof saved_path, "%s/saved.str", dir);
	expect(spit(store_path, a, a_n) == 0, "creator write");
	rs->set_persist(0);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "creator load");
		goto done;
	}
	chunk = image;
	expect(chunk->generation == 1 && chunk->flags == 0 && chunk->cell_count == 100u &&
		       chunk->object_count >= 3u,
	       "creator loaded");
	fill_terrain(chunk, terrain);
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			if (terrain[y][x] < 1u || terrain[y][x] > 5u)
				expect(0, "creator terrain");
		}
	}
	expect(one_walkable(terrain), "creator connected");
	hall = NULL;
	da = NULL;
	agent = NULL;
	agent_w = NULL;
	for (y = 0; y < (int)chunk->object_count; y++) {
		const struct proto_map5_pub *pub = pub_id(chunk, (uint64_t)(y + 1));
		const struct proto_map_object *obj = wire_object(chunk, (uint64_t)(y + 1));

		if (pub == NULL || obj == NULL)
			continue;
		if (obj->agent_mark == 1) {
			marks++;
			agent = pub;
			agent_w = obj;
			agent_oid = obj->object_id;
			actor = obj->actor_id;
		} else if (pub->designation_id == RULESET5_KIND_HALL) {
			hall_n++;
			if (hall == NULL)
				hall = pub;
		} else if (pub->designation_id == RULESET5_KIND_DEER) {
			deer_n++;
			if (da == NULL)
				da = pub;
		}
	}
	expect(marks == 1 && agent != NULL && agent_w != NULL, "one agent mark");
	expect(hall_n >= 1 && hall != NULL && hall->quantity == 0 && hall->capacity == 8 &&
		       hall->account_id == 0 && hall->name_len == 0,
	       "creator hall");
	expect(deer_n >= 1 && da != NULL && da->capacity == INT32_MIN && da->account_id == 0,
	       "creator deer");
	expect(agent->designation_id == RULESET5_KIND_PLAYER && agent->account_id == 0 &&
		       agent->name_len == 0 && agent->inventory_cap == 0 &&
		       agent->inventory_count == 0 && agent_w->health == 100 &&
		       agent_w->thirst == 0 && agent_w->hunger == 0 &&
		       actor >= PROTO_AGENT_ACTOR_BASE &&
		       agent_w->object_id < PROTO_PLAYER_OBJECT_BASE,
	       "creator agent");
	expect(entity_type(a, a_n, agent_oid, (uint16_t)PROTO_COMP_IDENTITY, (unsigned char *)&ident,
			   (uint16_t)sizeof ident) &&
		       ident.kind == (uint8_t)PROTO_IDENTITY_AGENT && ident.family_id == 0 &&
		       ident.actor_id == actor,
	       "creator identity");
	expect(entity_type(a, a_n, agent_oid, (uint16_t)PROTO_COMP_VITALS, (unsigned char *)&vitals,
			   (uint16_t)sizeof vitals) &&
		       vitals.health == 100 && vitals.thirst == 0 && vitals.hunger == 0,
	       "creator vitals");
	expect(!entity_type(a, a_n, agent_oid, (uint16_t)PROTO_COMP_ACCOUNT, NULL, 0),
	       "creator account");
	expect(!entity_type(a, a_n, agent_oid, (uint16_t)PROTO_COMP_INVENTORY, NULL, 0),
	       "creator inventory");
	expect(hall != NULL && agent != NULL && da != NULL &&
		       cheby(agent->x, agent->y, hall->x, hall->y) == 1 &&
		       four_reach(terrain, da->x, da->y, agent->x, agent->y),
	       "creator seats");
	expect(hall != NULL && agent != NULL && da != NULL &&
		       !(hall->x == agent->x && hall->y == agent->y) &&
		       !(da->x == agent->x && da->y == agent->y) &&
		       !(da->x == hall->x && da->y == hall->y),
	       "creator distinct");
	ax = agent != NULL ? agent->x : 0;
	ay = agent != NULL ? agent->y : 0;
	expect(rs->save(image, &saved, &saved_n) == 0 && saved == NULL, "flush off saves nothing");
	rs->set_persist(1);
	expect(rs->save(image, &saved, &saved_n) == 0 && saved == NULL, "clean store saves nothing");
	touched = image_terrain(image, 0, 0);
	touched = touched == PROTO_TERRAIN_FOREST ? PROTO_TERRAIN_PLAINS : PROTO_TERRAIN_FOREST;
	expect(ruleset5_test_set_terrain(0, 0, touched) == 0, "creator touch");
	expect(rs->save(image, &saved, &saved_n) == 0 && saved != NULL, "flush on saves");
	expect(saved != NULL &&
		       !entity_type(saved, saved_n, agent_oid, (uint16_t)PROTO_COMP_INVENTORY, NULL, 0),
	       "unclaimed save has no inventory");
	expect(spit(saved_path, saved, saved_n) == 0, "creator save write");
	free(image);
	image = NULL;
	if (rs->load(saved_path, &image, &nbytes) != 0) {
		expect(0, "creator reload");
		goto done;
	}
	chunk = image;
	agent_w = wire_object(chunk, agent_oid);
	expect(agent_w != NULL && agent_w->x == ax && agent_w->y == ay && agent_w->agent_mark == 1 &&
		       agent_w->actor_id == actor && image_terrain(image, 0, 0) == touched,
	       "flush keeps the agent");
	agent = pub_id(chunk, agent_oid);
	expect(agent != NULL && agent->inventory_cap == 0 && agent->inventory_count == 0,
	       "reloaded agent has no inventory");
	ticks = 0;
	base_gen = chunk->generation;
	play(rs, image, ACCOUNT2, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	agent_w = wire_object(chunk, agent_oid);
	player = pub_account(chunk, ACCOUNT2);
	expect(agent_w != NULL && agent_w->x == ax && agent_w->y == ay && player != NULL &&
		       player->object_id == PROTO_PLAYER_OBJECT_BASE + ACCOUNT2,
	       "other account leaves the agent");
	play(rs, image, actor, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	agent_w = wire_object(chunk, agent_oid);
	player = pub_account(chunk, actor);
	expect(agent_w != NULL && player != NULL && player->object_id == agent_oid &&
		       player->x == ax && player->y == ay &&
		       player->inventory_cap == 8 && player->inventory_count == 0 &&
		       agent_w->actor_id == actor &&
		       wire_object(chunk, PROTO_PLAYER_OBJECT_BASE + actor) == NULL,
	       "login binds the planted agent");
	play(rs, image, actor, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	agent_w = wire_object(chunk, agent_oid);
	expect(agent_w != NULL && agent_w->x == ax && agent_w->y == ay,
	       "second login keeps the planted cell");
done:
	rs->set_persist(0);
	free(saved);
	free(image);
	free(a);
	free(b);
	free(zero_a);
	free(zero_b);
	if (dir[0] != '\0') {
		unlink(store_path);
		unlink(saved_path);
		rmdir(dir);
	}
}

static void check_token(const struct sim_ruleset *rs)
{
	void *image = NULL;
	uint64_t nbytes = 0;
	struct proto_action slot;
	const struct proto_map_chunk *chunk;
	const struct proto_map5_result *row;
	const char token[] = "player:9";
	uint16_t n;

	if (rs->load(STORE_PATH, &image, &nbytes) != 0) {
		expect(0, "token load");
		return;
	}
	chunk = image;
	ticks = 0;
	base_gen = chunk->generation;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = ACCOUNT;
	slot.action_id = (uint16_t)PROTO_ACTION_W;
	n = (uint16_t)(sizeof token - 1u);
	slot.token_len = n;
	memcpy(slot.resume_token, token, n);
	rs->apply(image, &slot);
	close_tick(rs, image);
	if (tail_of(chunk)->result_count < 1) {
		expect(0, "token result");
		free(image);
		return;
	}
	row = &results_of(chunk)[tail_of(chunk)->result_count - 1u];
	expect(row->token_len == n, "token len");
	expect(memcmp(row->resume_token, token, n) == 0, "token bytes");
	expect(row->resume_token[n] == 0, "token tail");
	free(image);
}

/* Counters are not generation and not sim_tick. */
static void check_versions(const struct sim_ruleset *rs)
{
	void *image = NULL;
	uint64_t nbytes = 0;
	const struct proto_map_chunk *chunk;
	const struct proto_map5_tail *tail;
	const struct proto_map5_pub *self;
	const struct proto_map5_pub *deer;
	const struct proto_map5_pub *made;
	const struct proto_map5_result *row;
	const struct proto_map5_afford_actor *who;
	uint64_t world;
	uint64_t agent;
	uint64_t gen;
	uint64_t tick;
	uint16_t step = 0;
	int32_t cx = 0;
	int32_t cy = 0;
	int32_t hx = 0;
	int32_t hy = 0;
	int found;
	int y;
	int x;
	uint32_t i;

	if (rs->load(STORE_PATH, &image, &nbytes) != 0) {
		expect(0, "version load");
		return;
	}
	chunk = image;
	ticks = 0;
	base_gen = chunk->generation;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	tail = tail_of(chunk);
	expect(self != NULL, "version body");
	if (self == NULL) {
		free(image);
		return;
	}
	world = tail->world_version;
	agent = self->agent_version;
	gen = chunk->generation;
	tick = tail->sim_tick;
	who = afford_actor(chunk, ACCOUNT);
	expect(who != NULL, "version afford");
	if (who != NULL) {
		for (i = 0; i < who->action_count && i < PROTO_MAP5_AFFORD_ACTIONS; i++) {
			uint16_t id = who->actions[i].action_id;

			if (id == (uint16_t)PROTO_ACTION_W || id == (uint16_t)PROTO_ACTION_A ||
			    id == (uint16_t)PROTO_ACTION_S || id == (uint16_t)PROTO_ACTION_D) {
				step = id;
				break;
			}
		}
	}
	expect(step != 0, "version step");
	if (step == 0) {
		free(image);
		return;
	}
	play(rs, image, ACCOUNT, step, 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	tail = tail_of(chunk);
	row = &results_of(chunk)[tail->result_count - 1u];
	expect(self != NULL && tail->world_version == world, "move leaves world_version");
	expect(self != NULL && self->agent_version > agent, "move bumps agent_version");
	expect(row->world_version == tail->world_version, "move result world");
	expect(self != NULL && row->agent_version == self->agent_version, "move result agent");
	expect(chunk->generation > gen && tail->sim_tick > tick, "clocks still advance");

	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_GAME_MASTER, (uint16_t)PROTO_RESULT_OK, 0,
		"version master");
	tail = tail_of(chunk);
	world = tail->world_version;
	found = 0;
	for (y = 0; y < SIDE && !found; y++) {
		for (x = 0; x < SIDE; x++) {
			uint32_t terrain = image_terrain(image, x, y);

			if (terrain < PROTO_TERRAIN_COAST || terrain > PROTO_TERRAIN_FOREST)
				continue;
			if (cell_taken(chunk, x, y))
				continue;
			cx = x;
			cy = y;
			found = 1;
			break;
		}
	}
	expect(found, "version hall cell");
	if (!found) {
		free(image);
		return;
	}
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE, cx, cy, 20u, 0,
		(uint16_t)PROTO_RESULT_OK, 20u, "version hall");
	tail = tail_of(chunk);
	row = &results_of(chunk)[tail->result_count - 1u];
	expect(tail->world_version > world, "hall create bumps world_version");
	expect(row->world_version == tail->world_version, "hall result world");

	deer = pub_named(chunk, "deer");
	expect(deer != NULL, "version deer");
	if (deer == NULL) {
		free(image);
		return;
	}
	world = tail->world_version;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DESTROY, deer->x, deer->y, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "version destroy deer");
	tail = tail_of(chunk);
	row = &results_of(chunk)[tail->result_count - 1u];
	expect(tail->world_version > world, "deer destroy bumps world_version");
	expect(row->world_version == tail->world_version, "deer result world");

	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL, "version harvester");
	if (self == NULL) {
		free(image);
		return;
	}
	agent = self->agent_version;
	found = 0;
	for (y = self->y - 1; y <= self->y + 1 && !found; y++) {
		for (x = self->x - 1; x <= self->x + 1; x++) {
			uint32_t terrain;

			if (x == self->x && y == self->y)
				continue;
			if (x < 0 || y < 0 || x >= SIDE || y >= SIDE)
				continue;
			terrain = image_terrain(image, x, y);
			if (terrain < PROTO_TERRAIN_COAST || terrain > PROTO_TERRAIN_FOREST)
				continue;
			if (cell_taken(chunk, x, y))
				continue;
			hx = x;
			hy = y;
			found = 1;
			break;
		}
	}
	expect(found, "version deer cell");
	if (!found) {
		free(image);
		return;
	}
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE, hx, hy, 10u, 0,
		(uint16_t)PROTO_RESULT_OK, 10u, "version deer");
	made = pub_cell(chunk, hx, hy);
	expect(made != NULL, "version new deer");
	if (made == NULL) {
		free(image);
		return;
	}
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_HARVEST, made->object_id,
	     (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	tail = tail_of(chunk);
	row = &results_of(chunk)[tail->result_count - 1u];
	expect(self != NULL && self->agent_version > agent, "harvest bumps agent_version");
	expect(self != NULL && row->agent_version == self->agent_version, "harvest result agent");
	free(image);
}

static const struct proto_map5_publish *publish_of(const struct proto_map_chunk *image)
{
	return (const struct proto_map5_publish *)(cargos_of(image) + 1);
}

/* 1 when an object op names object_id. A short op fails the walk. */
static int ops_have(const struct proto_map5_publish *block, uint16_t code, uint64_t object_id)
{
	uint32_t off = 0;
	uint32_t i;
	int found = 0;

	if (block->op_bytes > PROTO_DELTA_MAX)
		return 0;
	for (i = 0; i < block->op_count; i++) {
		struct proto_delta_op op;

		if (off > block->op_bytes || sizeof op > block->op_bytes - off)
			return 0;
		memcpy(&op, block->ops + off, sizeof op);
		off += (uint32_t)sizeof op;
		if (op.reserved != 0 || op.nbytes > block->op_bytes - off)
			return 0;
		if (op.code == code && code == (uint16_t)PROTO_DELTA_OBJECT_REMOVE && op.nbytes >= 8u) {
			uint64_t id;

			memcpy(&id, block->ops + off, sizeof id);
			if (id == object_id)
				found = 1;
		}
		if (op.code == code && code == (uint16_t)PROTO_DELTA_OBJECT_REPLACE &&
		    op.nbytes >= sizeof(struct proto_map_object)) {
			struct proto_map_object obj;

			memcpy(&obj, block->ops + off, sizeof obj);
			if (obj.object_id == object_id)
				found = 1;
		}
		off += op.nbytes;
	}
	if (off != block->op_bytes)
		return 0;
	return found;
}

static uint16_t cardinal_step(const struct proto_map_chunk *image, uint64_t account)
{
	const struct proto_map5_afford_actor *who = afford_actor(image, account);
	uint32_t i;

	if (who == NULL)
		return 0;
	for (i = 0; i < who->action_count && i < PROTO_MAP5_AFFORD_ACTIONS; i++) {
		uint16_t id = who->actions[i].action_id;

		if (id == (uint16_t)PROTO_ACTION_W || id == (uint16_t)PROTO_ACTION_A ||
		    id == (uint16_t)PROTO_ACTION_S || id == (uint16_t)PROTO_ACTION_D)
			return id;
	}
	return 0;
}

/* Load is a full snapshot. A move and a deer destroy are deltas.
 * An explicit full request makes the next publish full.
 */
static void check_delta(const struct sim_ruleset *rs)
{
	void *image = NULL;
	uint64_t nbytes = 0;
	const struct proto_map_chunk *chunk;
	const struct proto_map5_publish *block;
	const struct proto_map5_pub *self;
	const struct proto_map5_pub *deer;
	uint64_t world;
	uint64_t body;
	uint64_t deer_id;
	uint16_t step;

	if (rs->load(STORE_PATH, &image, &nbytes) != 0) {
		expect(0, "delta load");
		return;
	}
	chunk = image;
	ticks = 0;
	base_gen = chunk->generation;
	block = publish_of(chunk);
	expect(block->kind == (uint32_t)PROTO_PUBLISH_FULL, "load publish is full");
	expect(block->op_count == 0 && block->op_bytes == 0, "load publish has no ops");

	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL, "delta body");
	if (self == NULL) {
		free(image);
		return;
	}
	step = cardinal_step(chunk, ACCOUNT);
	expect(step != 0, "delta step");
	if (step == 0) {
		free(image);
		return;
	}
	world = tail_of(chunk)->world_version;
	body = self->object_id;
	play(rs, image, ACCOUNT, step, 0, (uint16_t)PROTO_RESULT_OK, 0);
	block = publish_of(chunk);
	expect(block->kind == (uint32_t)PROTO_PUBLISH_DELTA, "move publishes a delta");
	expect(block->base_world_version == world, "move delta names the base world");
	expect(block->world_version == tail_of(chunk)->world_version, "move delta world");
	expect(block->reserved == 0, "move delta reserved");
	expect(ops_have(block, (uint16_t)PROTO_DELTA_OBJECT_REPLACE, body), "move replaces the body");

	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_GAME_MASTER, (uint16_t)PROTO_RESULT_OK, 0, "delta master");
	deer = pub_named(chunk, "deer");
	expect(deer != NULL, "delta deer");
	if (deer == NULL) {
		free(image);
		return;
	}
	world = tail_of(chunk)->world_version;
	deer_id = deer->object_id;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DESTROY, deer->x, deer->y, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "delta destroy deer");
	block = publish_of(chunk);
	expect(block->kind == (uint32_t)PROTO_PUBLISH_DELTA, "destroy publishes a delta");
	expect(block->base_world_version == world, "destroy delta names the base world");
	expect(tail_of(chunk)->world_version > world, "destroy advances world_version");
	expect(ops_have(block, (uint16_t)PROTO_DELTA_OBJECT_REMOVE, deer_id), "destroy removes the deer");

	step = cardinal_step(chunk, ACCOUNT);
	expect(step != 0, "delta step after destroy");
	if (step == 0) {
		free(image);
		return;
	}
	ruleset5_request_full();
	play(rs, image, ACCOUNT, step, 0, (uint16_t)PROTO_RESULT_OK, 0);
	block = publish_of(chunk);
	expect(block->kind == (uint32_t)PROTO_PUBLISH_FULL, "request full publishes a snapshot");
	expect(block->op_count == 0 && block->op_bytes == 0, "full publish has no ops");
	free(image);
}

static int cap_text(char *buf, size_t cap, unsigned long long schema, unsigned long long tick,
		    unsigned long long world, unsigned long long agent, unsigned long long expiry,
		    const char *afford, unsigned long long target, const char *token)
{
	int n;

	n = snprintf(buf, cap,
		     "(:capability-request :schema-version %llu :sim-tick %llu :seq 1 "
		     ":agent-id %llu :world-version %llu :agent-version %llu :expiry %llu "
		     ":affordance-id %s :arguments (:target %llu) :preconditions () "
		     ":constraints () :resume-token \"%s\" :sketch-id \"sketch\" "
		     ":cursor \"cursor\")",
		     schema, tick, (unsigned long long)ACCOUNT, world, agent, expiry, afford,
		     target, token);
	if (n < 0 || (size_t)n >= cap)
		return -1;
	return n;
}

static int token_is(const struct proto_map5_result *row, const char *token)
{
	size_t n = strlen(token);

	return row->token_len == n && memcmp(row->resume_token, token, n) == 0;
}

/* ENTER bumps the world. A packet behind that counter is STALE and does
 * not move. Schema 99 and a head of eval do not move. A current move-to
 * takes one cardinal step and echoes the token as a RESULT.
 */
static void check_capability(const struct sim_ruleset *rs)
{
	void *image = NULL;
	uint64_t nbytes = 0;
	struct proto_map_chunk *chunk;
	const struct proto_map5_pub *self;
	const struct proto_map5_result *row;
	struct proto_action slot;
	char text[512];
	int n;
	int32_t px;
	int32_t py;
	uint64_t world;
	uint64_t agent;
	uint64_t tick;
	const char *stale_tok = "stale-token";
	const char *schema_tok = "schema-token";
	const char *step_tok = "step-token";

	if (rs->load(STORE_PATH, &image, &nbytes) != 0) {
		expect(0, "capability load");
		return;
	}
	chunk = image;
	ticks = 0;
	base_gen = chunk->generation;
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_account(chunk, ACCOUNT);
	expect(self != NULL, "capability body");
	if (self == NULL) {
		free(image);
		return;
	}
	world = tail_of(chunk)->world_version;
	agent = self->agent_version;
	tick = tail_of(chunk)->sim_tick;
	px = self->x;
	py = self->y;
	expect(world > 0, "enter bumped world");
	expect(agent >= 1u, "enter bumped agent");
	expect(tick == 1u, "enter sim_tick");

	n = cap_text(text, sizeof text, 1, tick, 0, agent, tick + 8u, "move-to", 1, stale_tok);
	expect(n > 0, "stale packet");
	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = ACCOUNT;
	slot.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
	ruleset5_apply_capability(image, &slot, (const uint8_t *)text, (uint32_t)n);
	close_tick(rs, image);
	self = pub_account(chunk, ACCOUNT);
	expect(tail_of(chunk)->result_count >= 1, "stale result");
	if (self == NULL || tail_of(chunk)->result_count < 1) {
		free(image);
		return;
	}
	row = &results_of(chunk)[tail_of(chunk)->result_count - 1u];
	expect(self->x == px && self->y == py, "stale stays");
	expect(row->reserved1 == 1u, "stale flag");
	expect(row->result_code == (uint16_t)PROTO_VIEW_REJECT_STALE, "stale reason");
	expect(token_is(row, stale_tok), "stale token");

	world = tail_of(chunk)->world_version;
	agent = self->agent_version;
	tick = tail_of(chunk)->sim_tick;
	n = cap_text(text, sizeof text, 99, tick, world, agent, tick + 8u, "move-to", 1, schema_tok);
	expect(n > 0, "schema packet");
	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = ACCOUNT;
	slot.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
	ruleset5_apply_capability(image, &slot, (const uint8_t *)text, (uint32_t)n);
	close_tick(rs, image);
	self = pub_account(chunk, ACCOUNT);
	expect(tail_of(chunk)->result_count >= 1, "schema result");
	if (self == NULL || tail_of(chunk)->result_count < 1) {
		free(image);
		return;
	}
	row = &results_of(chunk)[tail_of(chunk)->result_count - 1u];
	expect(self->x == px && self->y == py, "schema stays");
	expect(row->reserved1 == 1u, "schema flag");
	expect(row->result_code == (uint16_t)PROTO_VIEW_REJECT_BAD_SCHEMA, "schema reason");
	expect(token_is(row, schema_tok), "schema token");

	{
		const char *ev = "(eval (something))";

		memset(&slot, 0, sizeof slot);
		slot.seq = seq_next++;
		slot.actor_id = ACCOUNT;
		slot.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
		ruleset5_apply_capability(image, &slot, (const uint8_t *)ev, (uint32_t)strlen(ev));
	}
	close_tick(rs, image);
	self = pub_account(chunk, ACCOUNT);
	expect(tail_of(chunk)->result_count >= 1, "eval result");
	if (self == NULL || tail_of(chunk)->result_count < 1) {
		free(image);
		return;
	}
	row = &results_of(chunk)[tail_of(chunk)->result_count - 1u];
	expect(self->x == px && self->y == py, "eval stays");
	expect(row->reserved1 == 1u, "eval flag");
	expect(row->result_code == (uint16_t)PROTO_VIEW_REJECT_BAD_FIELD, "eval reason");
	expect(row->token_len == 0, "eval token");

	world = tail_of(chunk)->world_version;
	agent = self->agent_version;
	tick = tail_of(chunk)->sim_tick;
	n = cap_text(text, sizeof text, 1, tick, world, agent, tick + 8u, "move-to", 1, step_tok);
	expect(n > 0, "step packet");
	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = ACCOUNT;
	slot.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
	ruleset5_apply_capability(image, &slot, (const uint8_t *)text, (uint32_t)n);
	close_tick(rs, image);
	self = pub_account(chunk, ACCOUNT);
	expect(tail_of(chunk)->result_count >= 1, "step result");
	if (self == NULL || tail_of(chunk)->result_count < 1) {
		free(image);
		return;
	}
	row = &results_of(chunk)[tail_of(chunk)->result_count - 1u];
	expect(self != NULL, "step body");
	expect(self != NULL && (self->x != px || self->y != py), "step moved");
	expect(self != NULL && ((self->x == px && (self->y == py + 1 || self->y == py - 1)) ||
				 (self->y == py && (self->x == px + 1 || self->x == px - 1))),
	       "step is one cardinal");
	expect(row->reserved1 == 0u, "step is a result");
	expect(row->result_code == (uint16_t)PROTO_RESULT_OK, "step ok");
	expect(token_is(row, step_tok), "step token");
	expect(row->action_id == (uint16_t)PROTO_ACTION_W ||
		       row->action_id == (uint16_t)PROTO_ACTION_A ||
		       row->action_id == (uint16_t)PROTO_ACTION_S ||
		       row->action_id == (uint16_t)PROTO_ACTION_D,
	       "step action");
	free(image);
}

/* reserved1 is the owner account. play_at leaves it 0, so spawnunit
 * cannot use that helper.
 */
static void play_owner(const struct sim_ruleset *rs, void *image, uint64_t actor, uint16_t id,
		       int32_t x, int32_t y, uint64_t target, uint32_t reserved1, uint16_t code,
		       uint64_t result_target, const char *what)
{
	struct proto_action slot;
	const struct proto_map_chunk *chunk = image;
	const struct proto_map5_tail *tail;
	const struct proto_map5_result *row;
	char msg[80];

	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = actor;
	slot.action_id = id;
	slot.x = x;
	slot.y = y;
	slot.target_id = target;
	slot.reserved1 = reserved1;
	rs->apply(image, &slot);
	close_tick(rs, image);
	tail = tail_of(chunk);
	snprintf(msg, sizeof msg, "%s code", what);
	if (tail->result_count < 1) {
		expect(0, msg);
		return;
	}
	row = &results_of(chunk)[tail->result_count - 1u];
	expect(row->result_code == code, msg);
	snprintf(msg, sizeof msg, "%s target", what);
	expect(row->target_id == result_target, msg);
}

static int open_cell(const struct proto_map_chunk *image, int x, int y)
{
	uint32_t terrain;

	if (x < 0 || y < 0 || x >= SIDE || y >= SIDE)
		return 0;
	terrain = image_terrain(image, x, y);
	if (terrain < PROTO_TERRAIN_COAST || terrain > PROTO_TERRAIN_FOREST)
		return 0;
	return !cell_taken(image, x, y);
}

/* A unit is not a login. DESTROY of that body does not name an account. */
static void check_spawnunit(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-unit-XXXXXX";
	char store_path[256];
	void *image = NULL;
	uint64_t nbytes = 0;
	const struct proto_map5_pub *pub;
	const struct proto_map_object *body;
	uint32_t owner = (uint32_t)(PROTO_AGENT_ACTOR_BASE + 1ull);
	uint64_t actor;
	int32_t ux = 0;
	int32_t uy = 0;
	int32_t nx;
	int32_t ny;
	int found;
	int y;
	int x;

	expect(mkdtemp(dir) != NULL, "unit dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "unit copy");
		goto done;
	}
	rs->set_persist(0);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "unit load");
		goto done;
	}
	ticks = 0;
	base_gen = ((struct proto_map_chunk *)image)->generation;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_PLAYER, (uint16_t)PROTO_RESULT_OK, 0, "unit member enter");
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, 0, 0, 7, owner,
		   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 7, "member spawn");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_GAME_MASTER, (uint16_t)PROTO_RESULT_OK, 0, "unit master enter");
	found = 0;
	for (y = 1; y < SIDE - 1 && !found; y++) {
		for (x = 1; x < SIDE - 1; x++) {
			if (!open_cell(image, x, y))
				continue;
			if (!open_cell(image, x, y + 1) || !open_cell(image, x - 1, y) ||
			    !open_cell(image, x, y - 1) || !open_cell(image, x + 1, y))
				continue;
			ux = x;
			uy = y;
			found = 1;
			break;
		}
	}
	expect(found, "unit cell");
	if (!found)
		goto done;
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, ux, uy, 7, 7u,
		   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 7, "spawn bad owner");
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, ux, uy, 0, owner,
		   (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0, "spawn caste 0");
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, ux, uy, 7, owner,
		   (uint16_t)PROTO_RESULT_OK, 7, "spawn unit");
	pub = pub_cell(image, ux, uy);
	expect(pub != NULL && pub->account_id == 0 && pub->designation_id == RULESET5_KIND_UNIT,
	       "unit pub");
	if (pub == NULL)
		goto done;
	{
		uint64_t object_id = pub->object_id;

		body = wire_object(image, object_id);
		actor = PROTO_UNIT_ACTOR_BASE + object_id;
		expect(body != NULL && body->designation_id == RULESET5_KIND_UNIT &&
			       body->caste_id == 7 && body->actor_id == actor && body->health == 100 &&
			       body->agent_mark == 1,
		       "unit body");
		expect(pub_account(image, actor) == NULL, "unit is not a login");
		expect(legal_has(rs, image, actor, (uint16_t)PROTO_ACTION_W), "unit W");
		expect(legal_has(rs, image, actor, (uint16_t)PROTO_ACTION_A), "unit A");
		expect(legal_has(rs, image, actor, (uint16_t)PROTO_ACTION_S), "unit S");
		expect(legal_has(rs, image, actor, (uint16_t)PROTO_ACTION_D), "unit D");
		{
			const struct proto_map_chunk *chunk = image;
			const struct proto_map5_tail *tail = tail_of(chunk);
			const struct proto_map5_result *row;
			struct proto_action slot;
			char text[512];
			int cn;

			cn = cap_text(text, sizeof text, 1, tail->sim_tick, tail->world_version, 0,
				      tail->sim_tick + 8ull, "move-to", 1, "acct-token");
			expect(cn > 0, "account packet");
			memset(&slot, 0, sizeof slot);
			slot.seq = seq_next++;
			slot.actor_id = PROTO_AGENT_ACTOR_BASE + 1ull;
			slot.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
			ruleset5_apply_capability(image, &slot, (const uint8_t *)text,
						  (uint32_t)cn);
			close_tick(rs, image);
			body = wire_object(image, object_id);
			tail = tail_of(chunk);
			expect(body != NULL && body->x == ux && body->y == uy, "account stays");
			expect(tail->result_count >= 1, "account result");
			if (body == NULL || tail->result_count < 1)
				goto done;
			row = &results_of(chunk)[tail->result_count - 1u];
			expect(row->result_code == (uint16_t)PROTO_RESULT_NO_ACTOR, "account no_actor");
		}
		play_at(rs, image, actor, (uint16_t)PROTO_ACTION_W, 0, 0, 0, 0,
			(uint16_t)PROTO_RESULT_OK, 0, "unit step");
		body = wire_object(image, object_id);
		nx = ux;
		ny = uy + 1;
		expect(body != NULL && body->x == nx && body->y == ny, "unit stepped");
		if (body == NULL)
			goto done;
		{
			const struct proto_map_chunk *chunk = image;
			const struct proto_map_object *deer = wire_object(image, 1);
			const struct proto_map5_pub *stepped = pub_id(chunk, object_id);
			const struct proto_map5_tail *tail;
			const struct proto_map5_result *row;
			struct proto_action slot;
			char text[512];
			int cn;
			int far;
			int32_t dx;
			int32_t dy;

			expect(deer != NULL && stepped != NULL, "unit deer");
			if (deer == NULL || stepped == NULL)
				goto done;
			dx = nx > deer->x ? nx - deer->x : deer->x - nx;
			dy = ny > deer->y ? ny - deer->y : deer->y - ny;
			far = dx > 1 || dy > 1;
			tail = tail_of(chunk);
			cn = cap_text(text, sizeof text, 1, tail->sim_tick, tail->world_version,
				      stepped->agent_version, tail->sim_tick + 8ull, "move-to", 1,
				      "unit-token");
			expect(cn > 0, "unit move packet");
			memset(&slot, 0, sizeof slot);
			slot.seq = seq_next++;
			slot.actor_id = actor;
			slot.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
			ruleset5_apply_capability(image, &slot, (const uint8_t *)text,
						  (uint32_t)cn);
			close_tick(rs, image);
			body = wire_object(image, object_id);
			tail = tail_of(chunk);
			expect(body != NULL && tail->result_count >= 1, "unit move result");
			if (body == NULL || tail->result_count < 1)
				goto done;
			row = &results_of(chunk)[tail->result_count - 1u];
			expect(row->result_code == (uint16_t)PROTO_RESULT_OK, "unit move ok");
			if (far) {
				expect((body->x == nx && (body->y == ny + 1 || body->y == ny - 1)) ||
					       (body->y == ny &&
						(body->x == nx + 1 || body->x == nx - 1)),
				       "unit move stepped");
			} else
				expect(body->x == nx && body->y == ny, "unit move already there");
		}
		play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DESTROY, body->x, body->y, 0, 0,
			(uint16_t)PROTO_RESULT_OK, 0, "destroy unit");
		expect(wire_object(image, object_id) == NULL, "unit body is gone");
	}
	expect(pub_cell(image, nx, ny) == NULL, "unit cell is empty");
done:
	if (rs->set_persist != NULL)
		rs->set_persist(0);
	free(image);
	unlink(store_path);
	rmdir(dir);
}

static int open_near(const struct proto_map_chunk *image, int32_t x, int32_t y,
		     int32_t avoid_x, int32_t avoid_y, int avoid, int32_t *ox, int32_t *oy)
{
	static const int dx[8] = {0, 1, 1, 1, 0, -1, -1, -1};
	static const int dy[8] = {1, 1, 0, -1, -1, -1, 0, 1};
	int i;

	for (i = 0; i < 8; i++) {
		int nx = (int)x + dx[i];
		int ny = (int)y + dy[i];

		if (avoid && nx == (int)avoid_x && ny == (int)avoid_y)
			continue;
		if (!open_cell(image, nx, ny))
			continue;
		*ox = nx;
		*oy = ny;
		return 1;
	}
	return 0;
}

static int find_open(const struct proto_map_chunk *image, int32_t *ox, int32_t *oy)
{
	int y;
	int x;

	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			if (!open_cell(image, x, y))
				continue;
			*ox = x;
			*oy = y;
			return 1;
		}
	}
	return 0;
}

static void expect_scan(const char *want, const char *what)
{
	struct proto_scan_text text;
	char got[PROTO_SCAN_MAX + 1u];

	memset(&text, 0, sizeof text);
	ruleset5_take_scan(&text);
	if (text.nbytes > PROTO_SCAN_MAX)
		text.nbytes = PROTO_SCAN_MAX;
	memcpy(got, text.bytes, text.nbytes);
	got[text.nbytes] = '\0';
	if (want != NULL && strcmp(got, want) == 0)
		return;
	fprintf(stderr, "fail: %s\n got:\n%s want:\n%s", what, got, want != NULL ? want : "");
	fails++;
}

static void expect_scan_none(const char *what)
{
	struct proto_scan_text text;

	memset(&text, 0, sizeof text);
	ruleset5_take_scan(&text);
	expect(text.nbytes == 0, what);
}

/* The cell readout. A player is refused. A game master reads an
 * empty cell, the fixture deer, a paused cell, a unit pack, two
 * bodies on one cell, a dropped meat, and a hall deposit.
 */
static void check_scan(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-scan-XXXXXX";
	char store_path[256];
	char card[1024];
	void *image = NULL;
	uint64_t nbytes = 0;
	const struct proto_map5_pub *self;
	const struct proto_map5_pub *pub;
	const char *deer_card =
		"scan 6 3\n"
		"deer 1\n"
		"at 6,3 kind 10 qty 5 cap 5\n"
		"pack 0\n";
	uint32_t owner = (uint32_t)(PROTO_AGENT_ACTOR_BASE + 1ull);
	uint64_t unit_id = 0;
	uint64_t actor = 0;
	uint64_t world = 0;
	uint64_t first = 0;
	uint64_t second = 0;
	uint64_t meat = 0;
	uint64_t hall_id = 0;
	uint32_t inv = 0;
	int32_t ex = 0;
	int32_t ey = 0;
	int32_t ux = 0;
	int32_t uy = 0;
	int32_t px = 0;
	int32_t py = 0;
	int32_t bx = 0;
	int32_t by = 0;
	int32_t dx = 0;
	int32_t dy = 0;
	int32_t hx = 0;
	int32_t hy = 0;
	int n;
	int i;

	expect(mkdtemp(dir) != NULL, "scan dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "scan copy");
		goto done;
	}
	rs->set_persist(0);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "scan load");
		goto done;
	}
	ticks = 0;
	base_gen = ((struct proto_map_chunk *)image)->generation;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_PLAYER, (uint16_t)PROTO_RESULT_OK, 0, "scan member");
	expect(!legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN), "player scan hidden");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, 6, 3, 0, 0,
		(uint16_t)PROTO_RESULT_NOT_AFFORDED, 0, "player scan");
	expect_scan_none("player scan text");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_GAME_MASTER, (uint16_t)PROTO_RESULT_OK, 0, "scan master");
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN), "master scan listed");
	expect(find_open(image, &ex, &ey), "scan empty cell");
	n = snprintf(card, sizeof card, "scan %d %d empty\n", (int)ex, (int)ey);
	expect(n > 0 && (size_t)n < sizeof card, "empty card");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, ex, ey, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "empty scan");
	expect_scan(card, "empty scan text");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, 10, 10, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "off map scan");
	expect_scan("scan 10 10 empty\n", "off map scan text");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, 6, 3, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "deer scan");
	expect_scan(deer_card, "deer scan text");

	rs->set_persist(4);
	close_tick(rs, image);
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_PAUSE, 0, (uint16_t)PROTO_RESULT_OK, 0);
	expect(legal_has(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN), "paused scan listed");
	world = tail_of(image)->world_version;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, 6, 3, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "paused deer scan");
	expect(tail_of(image)->world_version == world, "paused scan leaves world_version");
	expect_scan(deer_card, "paused deer scan text");
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_UNPAUSE, 0, (uint16_t)PROTO_RESULT_OK, 0);
	rs->set_persist(0);

	expect(open_near(image, 6, 3, 0, 0, 0, &ux, &uy), "unit beside the deer");
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, ux, uy, 4, owner,
		   (uint16_t)PROTO_RESULT_OK, 4, "scan spawn");
	pub = pub_cell(image, ux, uy);
	expect(pub != NULL && pub->designation_id == RULESET5_KIND_UNIT && pub->inventory_count == 0,
	       "fresh unit");
	if (pub == NULL)
		goto done;
	unit_id = pub->object_id;
	actor = PROTO_UNIT_ACTOR_BASE + unit_id;
	n = snprintf(card, sizeof card,
		     "scan %d %d\n"
		     "unit %llu actor %llu caste 4 owner %llu\n"
		     "at %d,%d kind 40 health 100 thirst 0 hunger 0\n"
		     "pack 0\n",
		     (int)ux, (int)uy, (unsigned long long)unit_id, (unsigned long long)actor,
		     (unsigned long long)owner, (int)ux, (int)uy);
	expect(n > 0 && (size_t)n < sizeof card, "fresh unit card");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, ux, uy, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "fresh unit scan");
	expect_scan(card, "fresh unit scan text");
	expect(!legal_has(rs, image, actor, (uint16_t)PROTO_ACTION_SCAN), "unit has no scan");
	for (i = 0; i < 5; i++)
		play(rs, image, actor, (uint16_t)PROTO_ACTION_HARVEST, 1, (uint16_t)PROTO_RESULT_OK,
		     0);
	pub = pub_cell(image, ux, uy);
	expect(pub != NULL && pub->inventory_count == 5, "unit holds five meats");
	if (pub == NULL)
		goto done;
	world = tail_of(image)->world_version;
	inv = pub->inventory_count;
	n = snprintf(card, sizeof card,
		     "scan %d %d\n"
		     "unit %llu actor %llu caste 4 owner %llu\n"
		     "at %d,%d kind 40 health 100 thirst 0 hunger 0\n"
		     "pack 5/8\n",
		     (int)ux, (int)uy, (unsigned long long)unit_id, (unsigned long long)actor,
		     (unsigned long long)owner, (int)ux, (int)uy);
	expect(n > 0 && (size_t)n < sizeof card, "packed unit card");
	for (i = 1; i <= 5 && n > 0 && (size_t)n < sizeof card; i++) {
		int wrote = snprintf(card + n, sizeof card - (size_t)n, "meat %llu qty 1\n",
				     (unsigned long long)(unit_id + (uint64_t)i));

		if (wrote < 0 || (size_t)wrote >= sizeof card - (size_t)n) {
			expect(0, "meat line");
			break;
		}
		n += wrote;
	}
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, ux, uy, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "packed unit scan");
	expect(tail_of(image)->world_version == world, "scan leaves world_version");
	pub = pub_cell(image, ux, uy);
	expect(pub != NULL && pub->inventory_count == inv, "scan leaves the pack");
	expect_scan(card, "packed unit scan text");

	expect(find_open(image, &bx, &by), "two body cell");
	expect(ruleset5_test_place(10, "deer", 4, bx, by, 5, 5, &first) == 0, "place first deer");
	expect(ruleset5_test_place(10, "deer", 4, bx, by, 5, 5, &second) == 0, "place second deer");
	n = snprintf(card, sizeof card,
		     "scan %d %d\n"
		     "deer %llu\n"
		     "deer %llu\n"
		     "at %d,%d kind 10 qty 5 cap 5\n"
		     "pack 0\n"
		     "at %d,%d kind 10 qty 5 cap 5\n"
		     "pack 0\n",
		     (int)bx, (int)by, (unsigned long long)second, (unsigned long long)first,
		     (int)bx, (int)by, (int)bx, (int)by);
	expect(n > 0 && (size_t)n < sizeof card, "two body card");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, bx, by, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "two body scan");
	expect_scan(card, "two body scan text");

	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DESTROY, 2, 4, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "remove fixture hall");
	self = pub_account(image, ACCOUNT);
	expect(self != NULL, "scan master body");
	if (self == NULL)
		goto done;
	px = self->x;
	py = self->y;
	expect(open_near(image, px, py, 0, 0, 0, &dx, &dy), "drop cell");
	expect(ruleset5_test_give(ACCOUNT, 11, "meat", 4, 1, &meat) == 0, "scan give meat");
	close_tick(rs, image);
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DROP, dx, dy, meat, 0,
		(uint16_t)PROTO_RESULT_OK, meat, "drop meat");
	n = snprintf(card, sizeof card,
		     "scan %d %d\n"
		     "meat %llu\n"
		     "at %d,%d kind 11 qty 1\n"
		     "pack 0\n",
		     (int)dx, (int)dy, (unsigned long long)meat, (int)dx, (int)dy);
	expect(n > 0 && (size_t)n < sizeof card, "dropped meat card");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, dx, dy, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "dropped meat scan");
	expect_scan(card, "dropped meat scan text");

	expect(open_near(image, px, py, dx, dy, 1, &hx, &hy), "hall cell");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_CREATE, hx, hy, 20, 0,
		(uint16_t)PROTO_RESULT_OK, 20, "scan create hall");
	pub = pub_cell(image, hx, hy);
	expect(pub != NULL && pub->designation_id == RULESET5_KIND_HALL, "created hall");
	if (pub == NULL)
		goto done;
	hall_id = pub->object_id;
	n = snprintf(card, sizeof card,
		     "scan %d %d\n"
		     "hall %llu\n"
		     "at %d,%d kind 20 qty 0 cap 100\n"
		     "pack 0/8\n",
		     (int)hx, (int)hy, (unsigned long long)hall_id, (int)hx, (int)hy);
	expect(n > 0 && (size_t)n < sizeof card, "fresh hall card");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, hx, hy, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "fresh hall scan");
	expect_scan(card, "fresh hall scan text");
	expect(ruleset5_test_give(ACCOUNT, 11, "meat", 4, 1, &meat) == 0, "hall give meat");
	close_tick(rs, image);
	play(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_DEPOSIT, meat, (uint16_t)PROTO_RESULT_OK, 0);
	n = snprintf(card, sizeof card,
		     "scan %d %d\n"
		     "hall %llu\n"
		     "at %d,%d kind 20 qty 1 cap 100\n"
		     "pack 1/8\n"
		     "meat %llu qty 1\n",
		     (int)hx, (int)hy, (unsigned long long)hall_id, (int)hx, (int)hy,
		     (unsigned long long)meat);
	expect(n > 0 && (size_t)n < sizeof card, "stocked hall card");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SCAN, hx, hy, 0, 0,
		(uint16_t)PROTO_RESULT_OK, 0, "stocked hall scan");
	expect_scan(card, "stocked hall scan text");
done:
	if (rs->set_persist != NULL)
		rs->set_persist(0);
	free(image);
	unlink(store_path);
	rmdir(dir);
}

/* pub_account cannot see a unit. Walk by object id instead. */
static int walk_body(const struct sim_ruleset *rs, void *image, uint64_t actor, uint64_t object_id,
		     int tx, int ty)
{
	uint32_t terrain[SIDE][SIDE];
	const struct proto_map5_pub *self = pub_id(image, object_id);
	uint16_t dirs[SIDE * SIDE];
	uint16_t best[SIDE * SIDE];
	int best_n = SIDE * SIDE + 1;
	int found = 0;
	int x;
	int y;
	int i;

	if (self == NULL)
		return 0;
	fill_terrain(image, terrain);
	fill_blocked(image, self->object_id);
	for (y = 0; y < SIDE; y++) {
		for (x = 0; x < SIDE; x++) {
			int dx = x > tx ? x - tx : tx - x;
			int dy = y > ty ? y - ty : ty - y;
			int n;

			if (dx != 1 || dy != 1 || !can_enter(terrain, x, y))
				continue;
			if (!cell_has_away(terrain, x, y, tx, ty))
				continue;
			n = path_to(terrain, self->x, self->y, x, y, dirs, SIDE * SIDE);
			if (n < 0 || n >= best_n)
				continue;
			best_n = n;
			found = 1;
			if (n > 0)
				memcpy(best, dirs, (size_t)n * sizeof best[0]);
		}
	}
	if (!found)
		return 0;
	for (i = 0; i < best_n; i++)
		play(rs, image, actor, best[i], 0, (uint16_t)PROTO_RESULT_OK, 0);
	self = pub_id(image, object_id);
	return self != NULL && cheby(self->x, self->y, tx, ty) == 1 && self->x != tx &&
	       self->y != ty;
}

/* A unit pack is keyed by the unit actor id. The player pack and the
 * hall stay as they were.
 */
static void check_unit_pack(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-pack-XXXXXX";
	char store_path[256];
	void *image = NULL;
	uint64_t nbytes = 0;
	const struct proto_map5_pub *pub;
	const struct proto_map5_pub *player;
	const struct proto_map5_pub *hall;
	const struct proto_map5_pub *deer;
	const struct proto_map5_cargo_pack *pack;
	const struct proto_map5_cargo_pack *player_pack;
	const struct proto_map_chunk *chunk;
	const struct proto_map5_result *row;
	uint32_t owner = (uint32_t)(PROTO_AGENT_ACTOR_BASE + 1ull);
	uint32_t player_count = 0;
	uint32_t hall_inv = 0;
	uint64_t object_id = 0;
	uint64_t actor = 0;
	uint64_t meat = 0;
	uint64_t version = 0;
	int32_t ux = 0;
	int32_t uy = 0;
	int32_t dx = 0;
	int32_t dy = 0;
	int stood;

	expect(mkdtemp(dir) != NULL, "pack dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "pack copy");
		goto done;
	}
	rs->set_persist(0);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "pack load");
		goto done;
	}
	ticks = 0;
	base_gen = ((struct proto_map_chunk *)image)->generation;
	chunk = image;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_PLAYER, (uint16_t)PROTO_RESULT_OK, 0, "pack member");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_GAME_MASTER, (uint16_t)PROTO_RESULT_OK, 0, "pack master");
	deer = pub_named(chunk, "deer");
	hall = pub_named(chunk, "hall");
	player = pub_account(chunk, ACCOUNT);
	player_pack = pack_of(chunk, ACCOUNT);
	expect(deer != NULL && hall != NULL && player != NULL && player_pack != NULL, "pack cast");
	if (deer == NULL || hall == NULL || player == NULL || player_pack == NULL)
		goto done;
	player_count = player_pack->count;
	expect(pack_of(chunk, hall->object_id) == NULL, "hall has no pack");
	expect(open_near(chunk, deer->x, deer->y, 0, 0, 0, &ux, &uy), "pack cell");
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, ux, uy, 7, owner,
		   (uint16_t)PROTO_RESULT_OK, 7, "pack spawn");
	pub = pub_cell(chunk, ux, uy);
	expect(pub != NULL && pub->account_id == 0 && pub->designation_id == RULESET5_KIND_UNIT,
	       "unit pub before harvest");
	if (pub == NULL)
		goto done;
	object_id = pub->object_id;
	actor = PROTO_UNIT_ACTOR_BASE + object_id;
	expect(pack_of(chunk, actor) == NULL, "unit has no pack yet");
	version = pub->agent_version;
	expect(!legal_has(rs, chunk, actor, (uint16_t)PROTO_ACTION_DROP), "drop waits for an item");
	expect(!legal_has(rs, chunk, actor, (uint16_t)PROTO_ACTION_DEPOSIT), "deposit waits");
	expect(!legal_has(rs, chunk, actor, (uint16_t)PROTO_ACTION_SCAN), "unit scan stays off");
	expect(!legal_has(rs, chunk, actor, (uint16_t)PROTO_ACTION_KICK), "unit kick stays off");
	play(rs, image, actor, (uint16_t)PROTO_ACTION_HARVEST, deer->object_id,
	     (uint16_t)PROTO_RESULT_OK, 0);
	pub = pub_id(chunk, object_id);
	pack = pack_of(chunk, actor);
	player_pack = pack_of(chunk, ACCOUNT);
	expect(pub != NULL && pub->account_id == 0, "unit account stays 0");
	expect(pub != NULL && pub->agent_version == version + 1ull, "harvest bumps the unit");
	expect(pack != NULL && pack->account_id == actor && pack->count == 1, "unit pack");
	expect(pack != NULL && pack->items[0].designation_id == (uint32_t)RULESET5_KIND_MEAT,
	       "unit meat");
	expect(player_pack != NULL && player_pack->count == player_count &&
		       player_pack->account_id == ACCOUNT,
	       "player pack unchanged");
	expect(pack_of(chunk, hall->object_id) == NULL, "hall still has no pack");
	if (pub == NULL || pack == NULL || tail_of(chunk)->result_count < 1)
		goto done;
	meat = pack->items[0].object_id;
	row = &results_of(chunk)[tail_of(chunk)->result_count - 1u];
	expect(row->actor_id == actor && row->agent_version == pub->agent_version,
	       "unit result version");
	{
		int drop_cell = open_near(chunk, pub->x, pub->y, deer->x, deer->y, 1, &dx, &dy);

		expect(drop_cell, "drop cell");
		if (!drop_cell)
			goto done;
	}
	expect(legal_has(rs, chunk, actor, (uint16_t)PROTO_ACTION_DROP), "unit drop listed");
	play_at(rs, image, actor, (uint16_t)PROTO_ACTION_DROP, dx, dy, meat, 0,
		(uint16_t)PROTO_RESULT_OK, meat, "unit drop");
	pack = pack_of(chunk, actor);
	expect(pack != NULL && pack->count == 0 && pack->account_id == actor, "empty pack stays");
	expect(legal_has(rs, chunk, actor, (uint16_t)PROTO_ACTION_PICKUP), "unit pickup listed");
	play_at(rs, image, actor, (uint16_t)PROTO_ACTION_PICKUP, dx, dy, meat, 0,
		(uint16_t)PROTO_RESULT_OK, meat, "unit pickup");
	pack = pack_of(chunk, actor);
	expect(pack != NULL && pack->count == 1 && pack->items[0].object_id == meat, "picked up");
	stood = walk_body(rs, image, actor, object_id, hall->x, hall->y);
	expect(stood, "unit beside the hall");
	if (!stood)
		goto done;
	hall = pub_named(chunk, "hall");
	expect(hall != NULL, "hall remains");
	if (hall == NULL)
		goto done;
	hall_inv = hall->inventory_count;
	expect(legal_has(rs, chunk, actor, (uint16_t)PROTO_ACTION_DEPOSIT), "unit deposit listed");
	play(rs, image, actor, (uint16_t)PROTO_ACTION_DEPOSIT, meat, (uint16_t)PROTO_RESULT_OK, 0);
	pack = pack_of(chunk, actor);
	hall = pub_named(chunk, "hall");
	player_pack = pack_of(chunk, ACCOUNT);
	pub = pub_id(chunk, object_id);
	expect(pack != NULL && pack->count == 0 && pack->account_id == actor, "deposited pack stays");
	expect(hall != NULL && hall->inventory_count == hall_inv + 1u, "hall took the meat");
	expect(hall != NULL && pack_of(chunk, hall->object_id) == NULL, "hall pack stays absent");
	expect(pub != NULL && pub->account_id == 0, "unit account after deposit");
	expect(player_pack != NULL && player_pack->count == player_count &&
		       player_pack->account_id == ACCOUNT,
	       "player pack after the unit");
done:
	if (rs->set_persist != NULL)
		rs->set_persist(0);
	free(image);
	unlink(store_path);
	rmdir(dir);
}

static int open_step(const struct proto_map_chunk *image, int32_t x, int32_t y, int32_t *nx,
		     int32_t *ny, uint16_t *dir)
{
	static const int dx[4] = {0, -1, 0, 1};
	static const int dy[4] = {1, 0, -1, 0};
	static const uint16_t act[4] = {
		(uint16_t)PROTO_ACTION_W, (uint16_t)PROTO_ACTION_A,
		(uint16_t)PROTO_ACTION_S, (uint16_t)PROTO_ACTION_D
	};
	int i;

	for (i = 0; i < 4; i++) {
		int tx = (int)x + dx[i];
		int ty = (int)y + dy[i];

		if (!open_cell(image, tx, ty))
			continue;
		*nx = tx;
		*ny = ty;
		*dir = act[i];
		return 1;
	}
	return 0;
}

static int cell_with_step(const struct proto_map_chunk *image, int32_t *x, int32_t *y,
			  uint16_t *dir)
{
	int32_t sy;
	int32_t sx;

	for (sy = 1; sy < SIDE - 1; sy++) {
		for (sx = 1; sx < SIDE - 1; sx++) {
			int32_t nx;
			int32_t ny;

			if (!open_cell(image, sx, sy))
				continue;
			if (!open_cell(image, sx, sy + 1) || !open_cell(image, sx - 1, sy) ||
			    !open_cell(image, sx, sy - 1) || !open_cell(image, sx + 1, sy))
				continue;
			if (!open_step(image, sx, sy, &nx, &ny, dir))
				continue;
			*x = sx;
			*y = sy;
			return 1;
		}
	}
	return 0;
}

static uint32_t caste_count(const struct proto_map_chunk *image, uint32_t caste)
{
	const struct proto_map_object *objects;
	uint32_t i;
	uint32_t n = 0;

	objects = (const struct proto_map_object *)((const unsigned char *)(image + 1) +
						    (size_t)image->cell_count *
							    sizeof(struct proto_map5_cell));
	for (i = 0; i < image->object_count && i < PROTO_MAP5_OBJECT_CAP; i++) {
		if (objects[i].designation_id == (uint32_t)RULESET5_KIND_UNIT &&
		    objects[i].caste_id == caste)
			n++;
	}
	return n;
}

static int cap_on(const struct sim_ruleset *rs, void *image, uint64_t actor, uint64_t world,
		  uint64_t agent, uint64_t target, const char *token, uint16_t *code,
		  uint32_t *flag)
{
	char text[512];
	struct proto_action slot;
	const struct proto_map_chunk *chunk = image;
	const struct proto_map5_tail *tail = tail_of(chunk);
	const struct proto_map5_result *row;
	int n;

	n = cap_text(text, sizeof text, 1, tail->sim_tick, world, agent, tail->sim_tick + 8ull,
		     "move-to", target, token);
	if (n <= 0)
		return -1;
	memset(&slot, 0, sizeof slot);
	slot.seq = seq_next++;
	slot.actor_id = actor;
	slot.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
	ruleset5_apply_capability(image, &slot, (const uint8_t *)text, (uint32_t)n);
	close_tick(rs, image);
	tail = tail_of(chunk);
	if (tail->result_count < 1)
		return -1;
	row = &results_of(chunk)[tail->result_count - 1u];
	*code = row->result_code;
	*flag = row->reserved1;
	return 0;
}

/* Sixteen living units of one caste is the caste cap. Players plus
 * living units fill the actor limit. A capability is stale against
 * that body's own counter.
 */
static void check_actor_views(const struct sim_ruleset *rs)
{
	char dir[] = "/tmp/ruleset5-views-XXXXXX";
	char store_path[256];
	void *image = NULL;
	uint64_t nbytes = 0;
	const struct proto_map_chunk *chunk;
	const struct proto_map5_pub *pub;
	const struct proto_map5_pub *deer;
	uint32_t owner = (uint32_t)(PROTO_AGENT_ACTOR_BASE + 1ull);
	uint64_t actor7 = 0;
	uint64_t actor8 = 0;
	uint64_t deer_id = 0;
	uint64_t born = 0;
	uint64_t stepped = 0;
	uint64_t other = 0;
	uint64_t last_id = 0;
	uint64_t world;
	int32_t sx = 0;
	int32_t sy = 0;
	int32_t nx = 0;
	int32_t ny = 0;
	int32_t ox = 0;
	int32_t oy = 0;
	int32_t px = 0;
	int32_t py = 0;
	uint16_t step = 0;
	uint16_t code = 0;
	uint32_t flag = 0;
	int guard;

	expect(mkdtemp(dir) != NULL, "views dir");
	if (dir[0] == '\0')
		return;
	snprintf(store_path, sizeof store_path, "%s/grid.str", dir);
	if (copy_store(store_path) != 0) {
		expect(0, "views copy");
		goto done;
	}
	rs->set_persist(0);
	if (rs->load(store_path, &image, &nbytes) != 0) {
		expect(0, "views load");
		goto done;
	}
	ticks = 0;
	base_gen = ((struct proto_map_chunk *)image)->generation;
	chunk = image;
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_PLAYER, (uint16_t)PROTO_RESULT_OK, 0, "views member");
	play_at(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
		(uint16_t)PROTO_ACCOUNT_GAME_MASTER, (uint16_t)PROTO_RESULT_OK, 0, "views master");
	deer = pub_named(chunk, "deer");
	expect(deer != NULL, "views deer");
	expect(cell_with_step(chunk, &sx, &sy, &step), "views step cell");
	if (deer == NULL || !cell_with_step(chunk, &sx, &sy, &step))
		goto done;
	deer_id = deer->object_id;
	expect(ruleset5_test_set_actor_limit(2) == 0, "actor limit two");
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, sx, sy, 7, owner,
		   (uint16_t)PROTO_RESULT_OK, 7, "limit spawn");
	pub = pub_cell(chunk, sx, sy);
	expect(pub != NULL && pub->designation_id == (uint32_t)RULESET5_KIND_UNIT &&
		       pub->account_id == 0 && pub->agent_version >= 1u,
	       "first unit counter");
	if (pub == NULL || pub->agent_version < 1u)
		goto done;
	actor7 = PROTO_UNIT_ACTOR_BASE + pub->object_id;
	born = pub->agent_version;
	last_id = pub->object_id;
	expect(find_open(chunk, &ox, &oy), "second caste cell");
	if (!find_open(chunk, &ox, &oy))
		goto done;
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, ox, oy, 8, owner,
		   (uint16_t)PROTO_RESULT_FULL, 8, "actor limit");
	expect(pub_cell(chunk, ox, oy) == NULL,
	       "unit spawn full when players plus units fill the actor limit");
	expect(ruleset5_test_set_actor_limit(PROTO_MAP5_AFFORD_ACTORS) == 0, "actor limit restored");
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, ox, oy, 8, owner,
		   (uint16_t)PROTO_RESULT_OK, 8, "other caste");
	pub = pub_cell(chunk, ox, oy);
	expect(pub != NULL && pub->agent_version >= 1u, "other caste counter");
	expect(pub != NULL && wire_object(chunk, pub->object_id) != NULL &&
		       wire_object(chunk, pub->object_id)->caste_id == 8,
	       "other caste body");
	if (pub == NULL || pub->agent_version < 1u)
		goto done;
	actor8 = PROTO_UNIT_ACTOR_BASE + pub->object_id;
	other = pub->agent_version;
	if (pub->object_id > last_id)
		last_id = pub->object_id;
	pub = pub_cell(chunk, sx, sy);
	expect(pub != NULL, "first unit stays");
	if (pub == NULL)
		goto done;
	px = pub->x;
	py = pub->y;
	expect(open_step(chunk, px, py, &nx, &ny, &step), "unit has a step");
	if (!open_step(chunk, px, py, &nx, &ny, &step))
		goto done;
	play(rs, image, actor7, step, 0, (uint16_t)PROTO_RESULT_OK, 0);
	pub = pub_id(chunk, actor7 - PROTO_UNIT_ACTOR_BASE);
	expect(pub != NULL && pub->x == nx && pub->y == ny && pub->agent_version == born + 1ull,
	       "step bumps that unit");
	if (pub == NULL)
		goto done;
	stepped = pub->agent_version;
	expect(stepped > other, "the stepped unit is ahead of the other");
	world = tail_of(chunk)->world_version;
	expect(cap_on(rs, image, actor7, world, born, deer_id, "own-behind", &code, &flag) == 0,
	       "behind packet");
	pub = pub_id(chunk, actor7 - PROTO_UNIT_ACTOR_BASE);
	expect(pub != NULL && pub->x == nx && pub->y == ny, "stale unit stays");
	expect(code == (uint16_t)PROTO_VIEW_REJECT_STALE && flag == 1u,
	       "unit behind its own counter is stale");
	world = tail_of(chunk)->world_version;
	expect(cap_on(rs, image, actor8, world, other - 1ull, deer_id, "other-behind", &code,
		      &flag) == 0,
	       "other behind packet");
	pub = pub_cell(chunk, ox, oy);
	expect(pub != NULL && pub->object_id == actor8 - PROTO_UNIT_ACTOR_BASE, "other stays put");
	expect(code == (uint16_t)PROTO_VIEW_REJECT_STALE && flag == 1u, "other behind is stale");
	world = tail_of(chunk)->world_version;
	expect(cap_on(rs, image, actor7, world, other, deer_id, "borrowed", &code, &flag) == 0,
	       "borrowed packet");
	pub = pub_id(chunk, actor7 - PROTO_UNIT_ACTOR_BASE);
	expect(pub != NULL && pub->x == nx && pub->y == ny && pub->agent_version == stepped,
	       "borrowed counter does not move the unit");
	expect(code == (uint16_t)PROTO_VIEW_REJECT_STALE && flag == 1u,
	       "unit does not inherit the other body's counter");
	world = tail_of(chunk)->world_version;
	expect(cap_on(rs, image, actor8, world, other, deer_id, "other-own", &code, &flag) == 0,
	       "other own packet");
	expect(code == (uint16_t)PROTO_RESULT_OK && flag == 0u,
	       "unit stamped with its own counter is accepted");
	world = tail_of(chunk)->world_version;
	expect(cap_on(rs, image, actor7, world, stepped, deer_id, "stepped-own", &code, &flag) == 0,
	       "stepped own packet");
	expect(code == (uint16_t)PROTO_RESULT_OK && flag == 0u, "stepped unit accepts its counter");
	for (guard = 0; caste_count(chunk, 7) < PROTO_ACTOR_CAP && guard < (int)PROTO_ACTOR_CAP;
	     guard++) {
		int32_t cx;
		int32_t cy;

		if (!find_open(chunk, &cx, &cy)) {
			expect(0, "room for a caste body");
			goto done;
		}
		play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, cx, cy, 7, owner,
			   (uint16_t)PROTO_RESULT_OK, 7, "caste body");
		pub = pub_cell(chunk, cx, cy);
		expect(pub != NULL && wire_object(chunk, pub->object_id) != NULL &&
			       wire_object(chunk, pub->object_id)->caste_id == 7,
		       "caste body placed");
		if (pub == NULL)
			goto done;
		if (pub->object_id > last_id)
			last_id = pub->object_id;
	}
	expect(caste_count(chunk, 7) == PROTO_ACTOR_CAP, "sixteen of one caste");
	if (!find_open(chunk, &ox, &oy)) {
		expect(0, "seventeenth cell");
		goto done;
	}
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, ox, oy, 7, owner,
		   (uint16_t)PROTO_RESULT_FULL, 7, "caste full");
	expect(pub_cell(chunk, ox, oy) == NULL, "seventeenth cell stays empty");
	expect(caste_count(chunk, 7) == PROTO_ACTOR_CAP, "seventeenth unit of one caste is full");
	play_owner(rs, image, ACCOUNT, (uint16_t)PROTO_ACTION_SPAWNUNIT, ox, oy, 9, owner,
		   (uint16_t)PROTO_RESULT_OK, 9, "id after refuse");
	pub = pub_cell(chunk, ox, oy);
	expect(pub != NULL && pub->object_id == last_id + 1ull, "a refused spawn does not take an id");
done:
	ruleset5_test_set_actor_limit(PROTO_MAP5_AFFORD_ACTORS);
	if (rs->set_persist != NULL)
		rs->set_persist(0);
	free(image);
	unlink(store_path);
	rmdir(dir);
}

int main(void)
{
	const struct sim_ruleset *rs = sim_ruleset5_export();

	expect(rs != NULL && rs->version == SIM_RULESET_VERSION, "export");
	expect(rs != NULL && strcmp(rs->name, "ruleset5") == 0, "name");
	if (rs == NULL || rs->load == NULL || rs->apply == NULL || rs->legal_actions == NULL)
		return 1;
	check_live(rs);
	check_cargo(rs);
	check_kinds(rs);
	check_two_halls(rs);
	check_pack_file(rs);
	check_persist(rs);
	check_cells(rs);
	check_store(rs);
	check_short(rs);
	check_tables(rs);
	check_edit(rs);
	check_pause(rs);
	check_empty_section(rs);
	check_bad_magic(rs);
	check_agent(rs);
	check_map_creator(rs);
	check_log(rs);
	check_token(rs);
	check_versions(rs);
	check_delta(rs);
	check_capability(rs);
	check_spawnunit(rs);
	check_scan(rs);
	check_unit_pack(rs);
	check_actor_views(rs);
	if (fails != 0) {
		fprintf(stderr, "%d checks failed\n", fails);
		return 1;
	}
	return 0;
}
