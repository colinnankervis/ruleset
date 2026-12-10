/* ruleset6. One ECS world per loaded STR6. Entities live in the
 * sparse set in ecs.h. load, apply, and legal_actions are adapters.
 *
 * The map path is one STR6 file. Its cells section is MAP6
 * version 1 and its entity section is OBJ6 version 1.
 * Component records are the OBJ6 prefix and PROTO_COMP_* types.
 * world_gen is copied from the
 * cells header and is not changed. A cell write stores the
 * current sim_tick in that cell's watermark. The published
 * image is the whole world. Communication extracts the 9 by 9.
 * set_persist bit 0 writes nothing when clear and, when set,
 * lets save copy cells and entities into one STR6 buffer.
 * Bits 1 and 2 are the pause switch.
 */

#include "rulesets/ruleset6.h"
#include "view/view.h"

#include "ecs.h"
#include "sim_event.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RULESET6_SIDE 200
#define RULESET6_ITEM_BASE 1000ull
#define CONTACT_CAP 128u
#define RULESET6_WORLD_CAP 64u

/* One counter for every world in this process. A burned id is not reused. */
static uint64_t issued = RULESET6_ITEM_BASE;

static uint64_t take_id(void)
{
	uint64_t id;

	id = __atomic_fetch_add(&issued, 1, __ATOMIC_RELAXED);
	if (id == 0 || id >= PROTO_PLAYER_OBJECT_BASE)
		return 0;
	if (id > UINT64_MAX - PROTO_UNIT_ACTOR_BASE)
		return 0;
	return id;
}

/* A stored or arriving id stays reserved. Player ids are not in this range. */
static void note_issued(uint64_t id)
{
	uint64_t cur;

	if (id == 0 || id >= PROTO_PLAYER_OBJECT_BASE || id == UINT64_MAX)
		return;
	id++;
	cur = __atomic_load_n(&issued, __ATOMIC_RELAXED);
	while (id > cur) {
		if (__atomic_compare_exchange_n(&issued, &cur, id, 0, __ATOMIC_RELAXED,
						__ATOMIC_RELAXED))
			return;
	}
}

struct contact_pair {
	uint32_t caste;
	uint32_t kind;
};

/* Last published live prefixes. The first project of a world is a
 * full snapshot. A later project diffs this shadow. */
struct publish_shadow {
	int have;
	uint64_t world_version;
	uint32_t cell_count;
	uint32_t object_count;
	struct proto_map6_cell cells[PROTO_MAP6_CELL_CAP];
	struct proto_map_object objects[PROTO_MAP6_OBJECT_CAP];
	uint16_t name_len[PROTO_MAP6_OBJECT_CAP];
	char name[PROTO_MAP6_OBJECT_CAP][PROTO_MAP6_NAME_MAX];
	struct proto_map6_affords affords;
	struct proto_map6_cargos cargos;
};

struct ruleset6_rt {
	struct proto_map6_affords afford_map;
	int afford_dirty;
	int store_dirty;
	int tick_blocked;
	int tick_latched;
	uint64_t tick_world;
	struct publish_shadow shadow;
	int publish_force_full;
	uint8_t delta_ops[PROTO_DELTA_MAX];
	struct contact_pair contact_seen[CONTACT_CAP];
	uint32_t contact_n;
	struct proto_enter enter_annex;
	int enter_annex_set;
	struct proto_scan_text scan_note;
};

static __thread struct ecs_world *tls_rs6;
static __thread struct ruleset6_rt *tls_rt;

static void rt_mark_store(struct ruleset6_rt *rt)
{
	__atomic_store_n(&rt->store_dirty, 1, __ATOMIC_RELAXED);
}

#define rs6 tls_rs6
#define afford_map tls_rt->afford_map
#define afford_dirty tls_rt->afford_dirty
#define store_dirty tls_rt->store_dirty
#define tick_blocked tls_rt->tick_blocked
#define tick_latched tls_rt->tick_latched
#define tick_world tls_rt->tick_world
#define shadow tls_rt->shadow
#define publish_force_full tls_rt->publish_force_full
#define delta_ops tls_rt->delta_ops
#define contact_seen tls_rt->contact_seen
#define contact_n tls_rt->contact_n
#define enter_annex tls_rt->enter_annex
#define enter_annex_set tls_rt->enter_annex_set
#define scan_note tls_rt->scan_note

static int persist_on;
static int pause_mode; /* 0 off, 1 any player, 2 game master */
static int trace_config;
static ruleset6_log_fn log_fn;
static ruleset6_note_fn note_fn;

struct ruleset6_link {
	void *image;
	struct ecs_world *world;
};

static struct ruleset6_link world_tab[RULESET6_WORLD_CAP];
static uint32_t world_n;
static pthread_mutex_t world_mu = PTHREAD_MUTEX_INITIALIZER;
/* World whose save buffer is still in the flush thread. That thread
 * has no binding. save_result puts the dirty flag back there.
 */
static struct ruleset6_rt *saved_rt;

static void ruleset6_bind(struct ecs_world *w)
{
	tls_rs6 = w;
	tls_rt = w != NULL ? (struct ruleset6_rt *)w->rt : NULL;
}

static struct ecs_world *world_lookup(void *image)
{
	struct ecs_world *found = NULL;
	uint32_t i;

	if (image == NULL)
		return NULL;
	pthread_mutex_lock(&world_mu);
	for (i = 0; i < world_n; i++) {
		if (world_tab[i].image == image)
			found = world_tab[i].world;
	}
	pthread_mutex_unlock(&world_mu);
	return found;
}

static int world_remember(void *image, struct ecs_world *w)
{
	int rc = -1;

	if (image == NULL || w == NULL)
		return -1;
	pthread_mutex_lock(&world_mu);
	if (world_n < RULESET6_WORLD_CAP) {
		world_tab[world_n].image = image;
		world_tab[world_n].world = w;
		world_n++;
		rc = 0;
	}
	pthread_mutex_unlock(&world_mu);
	return rc;
}

static void free_world(struct ecs_world *w)
{
	void *rt;

	if (w == NULL)
		return;
	rt = w->rt;
	if (tls_rs6 == w) {
		tls_rs6 = NULL;
		tls_rt = NULL;
	}
	free(rt);
	free(w);
}

void ruleset6_use(void *state)
{
	struct ecs_world *w = world_lookup(state);

	if (w == NULL || w->rt == NULL) {
		tls_rs6 = NULL;
		tls_rt = NULL;
		return;
	}
	tls_rs6 = w;
	tls_rt = (struct ruleset6_rt *)w->rt;
}

static void note_destroyed(struct ecs_world *w, uint64_t actor, uint64_t entity, uint64_t other,
			   const char *why);
static void note_gm_destroyed(struct ecs_world *w, uint32_t slot, uint64_t actor);
static void finish_account(struct ecs_world *w, struct proto_map6_chunk *chunk,
			   const struct proto_action *slot, uint64_t account, uint16_t code);
static void project(struct ecs_world *w, struct proto_map6_chunk *chunk);
static int item_kind(const struct ecs_world *w, uint32_t slot);
static uint32_t player_slot(const struct ecs_world *w, uint64_t actor);
static int unit_body(const struct ecs_world *w, uint32_t slot);
static uint32_t actor_body(const struct ecs_world *w, uint64_t actor);
static int paused;
static uint32_t afford_actor_limit = PROTO_MAP6_AFFORD_ACTORS;

void ruleset6_note_enter(const struct proto_enter *enter)
{
	if (tls_rt == NULL)
		return;
	memset(&enter_annex, 0, sizeof enter_annex);
	enter_annex_set = 0;
	if (enter == NULL)
		return;
	enter_annex = *enter;
	enter_annex_set = 1;
}

void ruleset6_take_scan(struct proto_scan_text *out)
{
	if (out == NULL || tls_rt == NULL)
		return;
	*out = scan_note;
	memset(&scan_note, 0, sizeof scan_note);
}

static void take_enter(struct proto_enter *out, int *set)
{
	*out = enter_annex;
	*set = enter_annex_set;
	memset(&enter_annex, 0, sizeof enter_annex);
	enter_annex_set = 0;
}

static void afford_touch(void)
{
	afford_dirty = 1;
}

static void store_touch(void)
{
	__atomic_store_n(&store_dirty, 1, __ATOMIC_RELAXED);
}

static void place(struct ecs_world *w, uint32_t slot, int32_t x, int32_t y)
{
	ecs_set_pos(w, slot, x, y);
	afford_touch();
}

/* World changes other observers can see. Not generation, not sim_tick. */
static void bump_world(struct ecs_world *w)
{
	w->world_version++;
}

/* That body's position, pack, or vitals. A player or a unit slot. */
static void bump_agent(struct ecs_world *w, uint32_t slot)
{
	if (slot >= ECS_MAX || w->sparse[slot] == ECS_NONE)
		return;
	if ((w->mask[slot] & ECS_PLAYER) == 0 && !unit_body(w, slot))
		return;
	w->agent_version[slot]++;
}

static void destroy_slot(struct ecs_world *w, uint32_t slot)
{
	int placed;

	if (slot >= ECS_MAX || w->sparse[slot] == ECS_NONE)
		return;
	placed = (w->mask[slot] & ECS_POS) != 0;
	ecs_destroy(w, slot);
	if (placed)
		afford_touch();
}

/* Drop the id from every inventory, then destroy contained
 * entities, then the entity. A hall or a player takes its
 * contents with it.
 */
static void unlink_held(struct ecs_world *w, uint64_t object_id)
{
	uint32_t i;

	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];

		if (w->mask[slot] & ECS_INV)
			ecs_inv_remove(w, slot, object_id);
	}
}

/* How many player logins were closed. Contents go first, so a carried
 * login is kicked before the body on the cell. A null chunk records
 * nothing: harvest and reap pass that. A unit keeps its socket.
 */
static uint32_t destroy_tree(struct ecs_world *w, uint32_t slot, uint64_t actor, const char *why,
			     struct proto_map6_chunk *chunk, const struct proto_action *cmd)
{
	uint64_t held[ECS_INV_CAP];
	uint64_t id;
	uint32_t n;
	uint32_t i;
	uint32_t kicks = 0;

	if (slot >= ECS_MAX || w->sparse[slot] == ECS_NONE)
		return 0;
	n = w->inv_n[slot];
	if (n > ECS_INV_CAP)
		n = ECS_INV_CAP;
	for (i = 0; i < n; i++)
		held[i] = w->inv[slot][i];
	for (i = 0; i < n; i++) {
		uint32_t item = ecs_find(w, held[i]);

		if (item != ECS_NONE)
			kicks += destroy_tree(w, item, actor, why, chunk, cmd);
	}
	if (w->sparse[slot] == ECS_NONE)
		return kicks;
	id = w->id[slot];
	/* Harvest names the harvester's body and the corpse as target.
	 * A game-master destroy names the GM body and this object as target.
	 */
	if (why != NULL && strcmp(why, "destroy") == 0)
		note_gm_destroyed(w, slot, actor);
	else {
		uint32_t who = actor_body(w, actor);
		uint64_t self = who != ECS_NONE ? w->id[who] : 0;

		note_destroyed(w, actor, self, id, why);
	}
	if (why != NULL && strcmp(why, "destroy") == 0 && chunk != NULL && cmd != NULL &&
	    (w->mask[slot] & ECS_PLAYER) != 0 && w->caste_id[slot] < 1 && w->account[slot] != 0) {
		finish_account(w, chunk, cmd, w->account[slot], (uint16_t)PROTO_RESULT_OK);
		kicks++;
	}
	unlink_held(w, id);
	destroy_slot(w, slot);
	return kicks;
}

/* Body is "map <path>: <why>". A null path stays quiet, which is
 * the generated-leaf load. The hook is the daemon line. Without it
 * the text keeps the old "simulation:" prefix.
 */
static void map_note(const char *path, const char *why)
{
	char line[PATH_MAX + 64];
	int n;

	if (path == NULL || why == NULL)
		return;
	n = snprintf(line, sizeof line, "map %s: %s", path, why);
	if (n < 0)
		return;
	if (note_fn != NULL) {
		note_fn(line);
		return;
	}
	fprintf(stderr, "simulation: %s\n", line);
}

/* Read the one store. A missing path, a short file, and a file
 * past the size cap all fail.
 */
static int read_file(const char *path, unsigned char **out, size_t *n, size_t min_n)
{
	int fd;
	struct stat st;
	unsigned char *buf;
	size_t got = 0;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		map_note(path, strerror(errno));
		return -1;
	}
	if (fstat(fd, &st) != 0) {
		map_note(path, strerror(errno));
		close(fd);
		return -1;
	}
	if (st.st_size < (off_t)min_n || st.st_size > (1 << 20)) {
		map_note(path, st.st_size < (off_t)min_n ? "short" : "bad image");
		close(fd);
		return -1;
	}
	buf = malloc((size_t)st.st_size);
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
		map_note(path, "short read");
		return -1;
	}
	*out = buf;
	*n = got;
	return 0;
}

static int grid_rect(const struct proto_map6_cell *cells, uint32_t count,
		     uint32_t *width, uint32_t *height)
{
	unsigned char seen[PROTO_MAP6_CELL_CAP];
	int32_t max_x = -1;
	int32_t max_y = -1;
	uint32_t i;

	if (width == NULL || height == NULL || count == 0 || count > PROTO_MAP6_CELL_CAP)
		return 0;
	for (i = 0; i < count; i++) {
		if (cells[i].x < 0 || cells[i].y < 0)
			return 0;
		if (cells[i].x > max_x)
			max_x = cells[i].x;
		if (cells[i].y > max_y)
			max_y = cells[i].y;
		if (cells[i].terrain_id < PROTO_TERRAIN_WATER ||
		    cells[i].terrain_id > PROTO_TERRAIN_MOUNTAIN)
			return 0;
	}
	if (max_x < 0 || max_y < 0)
		return 0;
	if ((uint32_t)max_x >= PROTO_MAP6_SIDE_MAX || (uint32_t)max_y >= PROTO_MAP6_SIDE_MAX)
		return 0;
	*width = (uint32_t)max_x + 1u;
	*height = (uint32_t)max_y + 1u;
	if ((uint64_t)(*width) * (uint64_t)(*height) != count)
		return 0;
	memset(seen, 0, count);
	for (i = 0; i < count; i++) {
		uint32_t slot = (uint32_t)cells[i].y * (*width) + (uint32_t)cells[i].x;

		if (slot >= count || seen[slot])
			return 0;
		seen[slot] = 1;
	}
	return 1;
}

static int parse_map6(const unsigned char *bytes, size_t n, struct proto_map6_chunk *chunk)
{
	size_t need;

	if (n < sizeof *chunk)
		return -1;
	memcpy(chunk, bytes, sizeof *chunk);
	if (chunk->magic != PROTO_MAP6_MAGIC || chunk->version != PROTO_MAP6_VERSION)
		return -1;
	if (chunk->reserved0 != 0 || chunk->reserved1 != 0)
		return -1;
	if (chunk->cell_count == 0 || chunk->cell_count > PROTO_MAP6_CELL_CAP ||
	    chunk->objects_reserved != 0)
		return -1;
	need = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell);
	if (n != need)
		return -1;
	return 0;
}

static uint16_t rd_u16(const unsigned char *p)
{
	uint16_t v;

	memcpy(&v, p, sizeof v);
	return v;
}

static uint32_t rd_u32(const unsigned char *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof v);
	return v;
}

static uint64_t rd_u64(const unsigned char *p)
{
	uint64_t v;

	memcpy(&v, p, sizeof v);
	return v;
}

static int32_t rd_i32(const unsigned char *p)
{
	int32_t v;

	memcpy(&v, p, sizeof v);
	return v;
}

static int take_comp(const unsigned char *bytes, size_t n, size_t *off,
		     uint16_t *type, const unsigned char **payload, uint16_t *sz)
{
	if (*off + sizeof(struct proto_comp_hdr) > n)
		return -1;
	*type = rd_u16(bytes + *off);
	*sz = rd_u16(bytes + *off + 2);
	*off += sizeof(struct proto_comp_hdr);
	if (*off + *sz > n)
		return -1;
	*payload = bytes + *off;
	*off += *sz;
	return 0;
}

static int apply_comp(struct ecs_world *w, uint32_t slot, uint16_t type,
		      const unsigned char *payload, uint16_t sz)
{
	if (type == PROTO_COMP_POSITION) {
		if (sz < 8)
			return -1;
		place(w, slot, rd_i32(payload), rd_i32(payload + 4));
		return 0;
	}
	if (type == PROTO_COMP_KIND) {
		if (sz < 4)
			return -1;
		ecs_set_kind(w, slot, rd_u32(payload));
		return 0;
	}
	if (type == PROTO_COMP_NAME) {
		uint16_t len;

		if (sz < 2)
			return -1;
		len = rd_u16(payload);
		if ((size_t)len + 2u > sz || len > PROTO_MAP6_NAME_MAX)
			return -1;
		ecs_set_name(w, slot, (const char *)(payload + 2), len);
		return 0;
	}
	if (type == PROTO_COMP_QUANTITY) {
		if (sz < 4)
			return -1;
		ecs_set_qty(w, slot, rd_i32(payload));
		return 0;
	}
	if (type == PROTO_COMP_CAPACITY) {
		if (sz < 4)
			return -1;
		ecs_set_cap(w, slot, rd_i32(payload));
		return 0;
	}
	if (type == PROTO_COMP_INVENTORY) {
		uint32_t count;
		uint32_t i;

		if (sz < 4)
			return -1;
		count = rd_u32(payload);
		if (count > ECS_INV_CAP || 4u + count * 8u > sz)
			return -1;
		if (count == 0) {
			w->mask[slot] |= ECS_INV;
			w->inv_n[slot] = 0;
			return 0;
		}
		for (i = 0; i < count; i++) {
			if (ecs_inv_add(w, slot, rd_u64(payload + 4 + i * 8u)) != 0)
				return -1;
		}
		return 0;
	}
	if (type == PROTO_COMP_ACCOUNT) {
		uint64_t account;

		if (sz < 8)
			return -1;
		account = rd_u64(payload);
		if (ecs_set_player(w, slot, account) != 0)
			return -1;
		return 0;
	}
	if (type == PROTO_COMP_VITALS) {
		if (sz != sizeof(struct proto_comp_vitals))
			return -1;
		if (payload[0] > 100 || payload[1] > 100 || payload[2] > 100)
			return -1;
		w->health[slot] = payload[0];
		w->thirst[slot] = payload[1];
		w->hunger[slot] = payload[2];
		w->mask[slot] |= ECS_VITALS;
		return 0;
	}
	if (type == PROTO_COMP_IDENTITY) {
		struct proto_comp_identity ident;

		if (sz != sizeof ident)
			return -1;
		memcpy(&ident, payload, sizeof ident);
		if (ident.kind != PROTO_IDENTITY_PLAYER &&
		    ident.kind != PROTO_IDENTITY_AGENT)
			return -1;
		if (ident.caste_len > 32)
			return -1;
		w->ident_kind[slot] = ident.kind;
		w->ident_singleton[slot] = ident.singleton;
		w->caste_len[slot] = ident.caste_len;
		w->family_id[slot] = 0;
		w->caste_id[slot] = ident.caste_id;
		w->ident_actor[slot] = ident.actor_id;
		memset(w->caste[slot], 0, 32);
		if (ident.caste_len != 0)
			memcpy(w->caste[slot], ident.caste, ident.caste_len);
		w->mask[slot] |= ECS_IDENTITY;
		return 0;
	}
	return 0;
}

static int parse_obj6(struct ecs_world *w, const unsigned char *bytes, size_t n)
{
	struct proto_obj6_chunk hdr;
	uint32_t e;
	size_t off;

	if (n < sizeof hdr)
		return -1;
	memcpy(&hdr, bytes, sizeof hdr);
	if (hdr.magic != PROTO_OBJ6_MAGIC || hdr.version != PROTO_OBJ6_VERSION)
		return -1;
	if (hdr.entity_count > ECS_MAX)
		return -1;
	off = sizeof hdr;
	for (e = 0; e < hdr.entity_count; e++) {
		uint64_t id;
		uint16_t comps;
		uint16_t i;
		uint32_t slot;

		if (off + PROTO_OBJ6_ENTITY_BYTES > n)
			return -1;
		id = rd_u64(bytes + off);
		comps = rd_u16(bytes + off + 8);
		off += PROTO_OBJ6_ENTITY_BYTES;
		slot = ecs_spawn(w, id);
		if (slot == ECS_NONE)
			return -1;
		if (id >= w->next_id && id < PROTO_PLAYER_OBJECT_BASE)
			w->next_id = id + 1u;
		note_issued(id);
		for (i = 0; i < comps; i++) {
			uint16_t type;
			uint16_t sz;
			const unsigned char *payload;

			if (take_comp(bytes, n, &off, &type, &payload, &sz) != 0)
				return -1;
			if (apply_comp(w, slot, type, payload, sz) != 0)
				return -1;
		}
		{
			int vitals = (w->mask[slot] & ECS_VITALS) != 0;
			int ident = (w->mask[slot] & ECS_IDENTITY) != 0;

			if (vitals != ident)
				return -1;
		}
	}
	if (off != n)
		return -1;
	if (w->next_id < RULESET6_ITEM_BASE)
		w->next_id = RULESET6_ITEM_BASE;
	w->generation = hdr.generation > w->generation ? hdr.generation : w->generation;
	return 0;
}

static int terrain_at(const struct ecs_world *w, int32_t x, int32_t y, uint32_t *terrain)
{
	uint32_t slot;

	if (w->width == 0 || w->height == 0 || x < 0 || y < 0)
		return 0;
	if ((uint32_t)x >= w->width || (uint32_t)y >= w->height)
		return 0;
	slot = (uint32_t)y * w->width + (uint32_t)x;
	if (slot >= w->cell_count)
		return 0;
	*terrain = w->cells[slot].terrain_id;
	return 1;
}

/* The only "looks legal" check for a destination cell. Rebuild
 * and the movement callback both call this. A missing cell or
 * blocked terrain is REJECTED. Another positioned entity is
 * NOT_AFFORDED. self is ECS_NONE when the actor is not placed yet.
 */
static int cell_enterable(const struct ecs_world *w, uint32_t self, int32_t x, int32_t y,
			  uint16_t *code, uint32_t *detail)
{
	uint32_t terrain;
	uint32_t occ[ECS_MAX];
	uint32_t n;
	uint32_t i;

	*code = (uint16_t)PROTO_RESULT_REJECTED;
	*detail = 0;
	if (!terrain_at(w, x, y, &terrain))
		return 0;
	if (terrain == PROTO_TERRAIN_WATER || terrain == PROTO_TERRAIN_MOUNTAIN) {
		*detail = terrain;
		return 0;
	}
	n = ecs_at(w, x, y, occ, ECS_MAX);
	for (i = 0; i < n; i++) {
		if (self != ECS_NONE && occ[i] == self)
			continue;
		if (w->mask[occ[i]] & ECS_POS) {
			*code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
			*detail = 0;
			return 0;
		}
	}
	return 1;
}

static int first_walkable(const struct ecs_world *w, int32_t *x, int32_t *y)
{
	int32_t yy;
	int32_t xx;

	for (yy = 0; yy < RULESET6_SIDE; yy++) {
		for (xx = 0; xx < RULESET6_SIDE; xx++) {
			uint16_t code;
			uint32_t detail;

			if (!cell_enterable(w, ECS_NONE, xx, yy, &code, &detail))
				continue;
			*x = xx;
			*y = yy;
			return 1;
		}
	}
	return 0;
}

typedef void (*afford_collect_fn)(const struct ecs_world *w, uint32_t self,
				  struct proto_afford_target *out, uint32_t *n);

static void collect_step(const struct ecs_world *w, uint32_t self, int32_t dx, int32_t dy,
			 struct proto_afford_target *out, uint32_t *n)
{
	struct proto_afford_target step;
	uint16_t code;
	uint32_t detail;

	if (*n >= PROTO_MAP6_AFFORD_TARGETS || (w->mask[self] & ECS_POS) == 0)
		return;
	step.entity_id = 0;
	step.x = w->x[self] + dx;
	step.y = w->y[self] + dy;
	if (!cell_enterable(w, self, step.x, step.y, &code, &detail))
		return;
	out[(*n)++] = step;
}

static void collect_w(const struct ecs_world *w, uint32_t self, struct proto_afford_target *out,
		      uint32_t *n)
{
	collect_step(w, self, 0, 1, out, n);
}

static void collect_a(const struct ecs_world *w, uint32_t self, struct proto_afford_target *out,
		      uint32_t *n)
{
	collect_step(w, self, -1, 0, out, n);
}

static void collect_s(const struct ecs_world *w, uint32_t self, struct proto_afford_target *out,
		      uint32_t *n)
{
	collect_step(w, self, 0, -1, out, n);
}

static void collect_d(const struct ecs_world *w, uint32_t self, struct proto_afford_target *out,
		      uint32_t *n)
{
	collect_step(w, self, 1, 0, out, n);
}

/* Chebyshev distance at most 1: the same cell or any of the
 * eight neighbors. max(|dx|, |dy|) <= 1.
 */
static int within_one(const struct ecs_world *w, uint32_t a, uint32_t b)
{
	int32_t dx;
	int32_t dy;

	if ((w->mask[a] & ECS_POS) == 0 || (w->mask[b] & ECS_POS) == 0)
		return 0;
	dx = w->x[a] - w->x[b];
	dy = w->y[a] - w->y[b];
	if (dx < 0)
		dx = -dx;
	if (dy < 0)
		dy = -dy;
	return dx <= 1 && dy <= 1;
}

/* Shared by the harvest collector and the harvest callback.
 * The callback calls it only after the published-map backstop.
 */
static int harvest_ok(const struct ecs_world *w, uint32_t who, uint32_t deer, uint16_t *code)
{
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		*code = (uint16_t)PROTO_RESULT_NO_ACTOR;
		return 0;
	}
	if (deer == ECS_NONE || (w->mask[deer] & (ECS_POS | ECS_KIND)) != (ECS_POS | ECS_KIND) ||
	    w->kind[deer] != RULESET6_KIND_DEER) {
		*code = (uint16_t)PROTO_RESULT_NO_TARGET;
		return 0;
	}
	if (!within_one(w, who, deer)) {
		*code = (uint16_t)PROTO_RESULT_OUT_OF_RANGE;
		return 0;
	}
	if ((w->mask[deer] & ECS_QTY) == 0 || w->qty[deer] <= 0) {
		*code = (uint16_t)PROTO_RESULT_EMPTY;
		return 0;
	}
	if (w->inv_n[who] >= ECS_INV_CAP) {
		*code = (uint16_t)PROTO_RESULT_FULL;
		return 0;
	}
	*code = (uint16_t)PROTO_RESULT_OK;
	return 1;
}

/* Quantity of this item. A live entity with no ECS_QTY counts as 1.
 * Callers do not use this on a missing entity.
 */
static int32_t item_add(const struct ecs_world *w, uint32_t item)
{
	if (item != ECS_NONE && (w->mask[item] & ECS_QTY))
		return w->qty[item];
	return 1;
}

/* A hall or a bag. Deposit names one of these. A living pack is
 * a withdraw source and is not a deposit target.
 */
static int deposit_container(uint32_t kind)
{
	return kind == RULESET6_KIND_HALL || kind == RULESET6_KIND_BAG;
}

/* The single positioned hall or bag within Chebyshev range, or none.
 * Two containers suppress deposit. A carried bag has no cell.
 */
static int hall_in_range(const struct ecs_world *w, uint32_t who, uint32_t *hall_out)
{
	uint32_t i;
	uint32_t found = ECS_NONE;
	uint32_t n = 0;

	if ((w->mask[who] & ECS_POS) == 0)
		return 0;
	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];

		if ((w->mask[slot] & (ECS_POS | ECS_KIND)) != (ECS_POS | ECS_KIND))
			continue;
		if (!deposit_container(w->kind[slot]))
			continue;
		if (!within_one(w, who, slot))
			continue;
		n++;
		found = slot;
	}
	if (n != 1)
		return 0;
	*hall_out = found;
	return 1;
}

/* A hall is a list of body ids. Quantity and capacity are not a
 * second stock. A free slot is the only limit.
 */
static int hall_accepts(const struct ecs_world *w, uint32_t hall, uint32_t item)
{
	(void)item;
	if (w->inv_n[hall] >= ECS_INV_CAP)
		return 0;
	return 1;
}

static int inv_has(const struct ecs_world *w, uint32_t slot, uint64_t object_id)
{
	uint32_t i;
	uint32_t n = w->inv_n[slot];

	if (n > ECS_INV_CAP)
		n = ECS_INV_CAP;
	for (i = 0; i < n; i++) {
		if (w->inv[slot][i] == object_id)
			return 1;
	}
	return 0;
}

static int inv_index(const struct ecs_world *w, uint32_t slot, uint64_t object_id,
		     uint32_t *index)
{
	uint32_t i;
	uint32_t n = w->inv_n[slot];

	if (n > ECS_INV_CAP)
		n = ECS_INV_CAP;
	for (i = 0; i < n; i++) {
		if (w->inv[slot][i] != object_id)
			continue;
		*index = i;
		return 0;
	}
	return -1;
}

/* Shared by the deposit callback after the published-map backstop.
 * who is the player slot. item_id is the carried item.
 */
static int deposit_ok(const struct ecs_world *w, uint32_t who, uint64_t item_id, uint16_t *code)
{
	uint32_t hall;
	uint32_t item;

	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		*code = (uint16_t)PROTO_RESULT_NO_ACTOR;
		return 0;
	}
	if (!hall_in_range(w, who, &hall)) {
		*code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
		return 0;
	}
	if (!inv_has(w, who, item_id)) {
		*code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
		return 0;
	}
	item = ecs_find(w, item_id);
	if (item == ECS_NONE) {
		*code = (uint16_t)PROTO_RESULT_NO_TARGET;
		return 0;
	}
	if (!item_kind(w, item)) {
		*code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
		return 0;
	}
	if (!hall_accepts(w, hall, item)) {
		*code = (uint16_t)PROTO_RESULT_FULL;
		return 0;
	}
	*code = (uint16_t)PROTO_RESULT_OK;
	return 1;
}

static void collect_matches(const struct ecs_world *w, uint32_t self,
			    int (*ok)(const struct ecs_world *, uint32_t, uint32_t, uint16_t *),
			    struct proto_afford_target *out, uint32_t *n)
{
	uint32_t i;

	if ((w->mask[self] & ECS_POS) == 0)
		return;
	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];
		uint16_t code;
		struct proto_afford_target tg;

		if (*n >= PROTO_MAP6_AFFORD_TARGETS)
			return;
		if (!ok(w, self, slot, &code))
			continue;
		tg.entity_id = w->id[slot];
		tg.x = w->x[slot];
		tg.y = w->y[slot];
		out[(*n)++] = tg;
	}
}

static void collect_harvest(const struct ecs_world *w, uint32_t self,
			    struct proto_afford_target *out, uint32_t *n)
{
	collect_matches(w, self, harvest_ok, out, n);
}

static void collect_deposit(const struct ecs_world *w, uint32_t self,
			    struct proto_afford_target *out, uint32_t *n)
{
	uint32_t hall;
	uint32_t i;
	uint32_t count;

	if ((w->mask[self] & ECS_POS) == 0)
		return;
	if (!hall_in_range(w, self, &hall))
		return;
	count = w->inv_n[self];
	if (count > ECS_INV_CAP)
		count = ECS_INV_CAP;
	for (i = 0; i < count; i++) {
		uint64_t id = w->inv[self][i];
		uint32_t item;
		struct proto_afford_target tg;

		if (*n >= PROTO_MAP6_AFFORD_TARGETS)
			return;
		item = ecs_find(w, id);
		if (item == ECS_NONE || !item_kind(w, item))
			continue;
		if (!hall_accepts(w, hall, item))
			continue;
		tg.entity_id = id;
		tg.x = w->x[hall];
		tg.y = w->y[hall];
		out[(*n)++] = tg;
	}
}

static int actor_gm(const struct ecs_world *w, uint32_t self)
{
	return self < ECS_MAX && (w->mask[self] & ECS_PLAYER) != 0 && w->gm[self] != 0;
}

/* A carried or ground item. Kind 0 is no designation. A hall stays
 * on its cell. Every other kind is cargo, including a bag, a corpse,
 * a living deer, a player, and a unit.
 */
static int item_kind(const struct ecs_world *w, uint32_t slot)
{
	if ((w->mask[slot] & ECS_KIND) == 0 || w->kind[slot] == 0)
		return 0;
	if (w->kind[slot] == RULESET6_KIND_HALL)
		return 0;
	return 1;
}

static void add_target(struct proto_afford_target *out, uint32_t *n, uint64_t entity, int32_t x,
		       int32_t y)
{
	if (*n >= PROTO_MAP6_AFFORD_TARGETS)
		return;
	out[*n].entity_id = entity;
	out[*n].x = x;
	out[*n].y = y;
	(*n)++;
}

/* One marker so the action id is published. The cell is the
 * command's x, y, checked in apply.
 */
static void collect_gm_mark(const struct ecs_world *w, uint32_t self,
			    struct proto_afford_target *out, uint32_t *n)
{
	if (!actor_gm(w, self))
		return;
	add_target(out, n, ~0ull, INT32_MIN, INT32_MIN);
}

/* Kick, destroy, death, scan, create, and terrain stay listed and
 * still apply while the tick is paused. The collectors publish them
 * only for a game master. Scan reads the cell and does not edit it.
 */
static int gm_edit(uint16_t action_id)
{
	return action_id == (uint16_t)PROTO_ACTION_KICK ||
	       action_id == (uint16_t)PROTO_ACTION_DESTROY ||
	       action_id == (uint16_t)PROTO_ACTION_DEATH ||
	       action_id == (uint16_t)PROTO_ACTION_SCAN ||
	       action_id == (uint16_t)PROTO_ACTION_CREATE ||
	       action_id == (uint16_t)PROTO_ACTION_MODIFY_TERRAIN;
}

/* pause_mode 1 is any player. 2 is a game master. 0 offers neither. */
static int pause_allowed(const struct ecs_world *w, uint32_t self)
{
	if ((w->mask[self] & (ECS_PLAYER | ECS_POS)) != (ECS_PLAYER | ECS_POS))
		return 0;
	if (pause_mode == 1)
		return 1;
	if (pause_mode == 2)
		return actor_gm(w, self);
	return 0;
}

static void collect_pause(const struct ecs_world *w, uint32_t self,
			  struct proto_afford_target *out, uint32_t *n)
{
	if (paused || !pause_allowed(w, self))
		return;
	add_target(out, n, ~0ull, INT32_MIN, INT32_MIN);
}

static void collect_unpause(const struct ecs_world *w, uint32_t self,
			    struct proto_afford_target *out, uint32_t *n)
{
	if (!paused || !pause_allowed(w, self))
		return;
	add_target(out, n, ~0ull, INT32_MIN, INT32_MIN);
}

/* One marker. The command's target_id carries the mode or the id. */
static void collect_trace(const struct ecs_world *w, uint32_t self,
			  struct proto_afford_target *out, uint32_t *n)
{
	if (!trace_config || !actor_gm(w, self))
		return;
	add_target(out, n, ~0ull, INT32_MIN, INT32_MIN);
}

static void collect_terrain(const struct ecs_world *w, uint32_t self,
			    struct proto_afford_target *out, uint32_t *n)
{
	uint32_t terrain;

	if (!actor_gm(w, self))
		return;
	for (terrain = PROTO_TERRAIN_WATER; terrain <= PROTO_TERRAIN_MOUNTAIN; terrain++)
		add_target(out, n, terrain, 0, 0);
}

static void collect_pickup(const struct ecs_world *w, uint32_t self,
			   struct proto_afford_target *out, uint32_t *n)
{
	uint32_t i;

	if ((w->mask[self] & ECS_POS) == 0 || w->inv_n[self] >= ECS_INV_CAP)
		return;
	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];

		if (*n >= PROTO_MAP6_AFFORD_TARGETS)
			return;
		if (slot == self || (w->mask[slot] & ECS_POS) == 0 || !item_kind(w, slot))
			continue;
		if (!within_one(w, self, slot))
			continue;
		add_target(out, n, w->id[slot], w->x[slot], w->y[slot]);
	}
}

static void collect_drop(const struct ecs_world *w, uint32_t self, struct proto_afford_target *out,
			 uint32_t *n)
{
	uint32_t i;
	uint32_t count;

	if ((w->mask[self] & ECS_POS) == 0)
		return;
	count = w->inv_n[self];
	if (count > ECS_INV_CAP)
		count = ECS_INV_CAP;
	for (i = 0; i < count; i++) {
		uint64_t id = w->inv[self][i];
		uint32_t item = ecs_find(w, id);

		if (*n >= PROTO_MAP6_AFFORD_TARGETS)
			return;
		if (item == ECS_NONE || !item_kind(w, item))
			continue;
		add_target(out, n, id, 0, 0);
	}
}

/* Hall, bag, and a player or unit pack, living or dead. The holder's
 * own pack is excluded by the caller. A carried bag has no cell, so
 * it is not a source until it is dropped.
 */
static int container_kind(uint32_t kind)
{
	return kind == RULESET6_KIND_HALL || kind == RULESET6_KIND_BAG ||
	       kind == RULESET6_KIND_PLAYER || kind == RULESET6_KIND_DEAD_PLAYER ||
	       kind == RULESET6_KIND_UNIT || kind == RULESET6_KIND_DEAD_UNIT;
}

static uint32_t holder_of(const struct ecs_world *w, uint64_t item_id)
{
	uint32_t i;

	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];

		if ((w->mask[slot] & ECS_INV) == 0)
			continue;
		if (inv_has(w, slot, item_id))
			return slot;
	}
	return ECS_NONE;
}

static int withdraw_ok(const struct ecs_world *w, uint32_t who, uint64_t item_id, uint16_t *code)
{
	uint32_t item;
	uint32_t holder;

	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		*code = (uint16_t)PROTO_RESULT_NO_ACTOR;
		return 0;
	}
	item = ecs_find(w, item_id);
	if (item == ECS_NONE) {
		*code = (uint16_t)PROTO_RESULT_NO_TARGET;
		return 0;
	}
	if (!item_kind(w, item)) {
		*code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
		return 0;
	}
	holder = holder_of(w, item_id);
	if (holder == ECS_NONE || holder == who ||
	    (w->mask[holder] & (ECS_POS | ECS_KIND)) != (ECS_POS | ECS_KIND) ||
	    !container_kind(w->kind[holder]) || !within_one(w, who, holder)) {
		*code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
		return 0;
	}
	if (w->inv_n[who] >= ECS_INV_CAP) {
		*code = (uint16_t)PROTO_RESULT_FULL;
		return 0;
	}
	*code = (uint16_t)PROTO_RESULT_OK;
	return 1;
}

static void collect_withdraw(const struct ecs_world *w, uint32_t self,
			     struct proto_afford_target *out, uint32_t *n)
{
	uint32_t i;

	if ((w->mask[self] & ECS_POS) == 0)
		return;
	for (i = 0; i < w->n; i++) {
		uint32_t holder = w->dense[i];
		uint32_t k;
		uint32_t count;

		if ((w->mask[holder] & ECS_INV) == 0)
			continue;
		count = w->inv_n[holder];
		if (count > ECS_INV_CAP)
			count = ECS_INV_CAP;
		for (k = 0; k < count; k++) {
			uint16_t code;
			uint64_t id = w->inv[holder][k];
			struct proto_afford_target tg;

			if (*n >= PROTO_MAP6_AFFORD_TARGETS)
				return;
			if (!withdraw_ok(w, self, id, &code))
				continue;
			tg.entity_id = id;
			tg.x = w->x[holder];
			tg.y = w->y[holder];
			out[(*n)++] = tg;
		}
	}
}

/* Registering another action adds a row here. The cache layout
 * and the publish walk do not change.
 */
static const struct {
	uint16_t action_id;
	afford_collect_fn collect;
} afford_regs[] = {
	{ (uint16_t)PROTO_ACTION_W, collect_w },
	{ (uint16_t)PROTO_ACTION_A, collect_a },
	{ (uint16_t)PROTO_ACTION_S, collect_s },
	{ (uint16_t)PROTO_ACTION_D, collect_d },
	{ (uint16_t)PROTO_ACTION_HARVEST, collect_harvest },
	{ (uint16_t)PROTO_ACTION_DEPOSIT, collect_deposit },
	{ (uint16_t)PROTO_ACTION_WITHDRAW, collect_withdraw },
	{ (uint16_t)PROTO_ACTION_KICK, collect_gm_mark },
	{ (uint16_t)PROTO_ACTION_DESTROY, collect_gm_mark },
	{ (uint16_t)PROTO_ACTION_DEATH, collect_gm_mark },
	{ (uint16_t)PROTO_ACTION_SCAN, collect_gm_mark },
	{ (uint16_t)PROTO_ACTION_CREATE, collect_gm_mark },
	{ (uint16_t)PROTO_ACTION_MODIFY_TERRAIN, collect_terrain },
	{ (uint16_t)PROTO_ACTION_PICKUP, collect_pickup },
	{ (uint16_t)PROTO_ACTION_DROP, collect_drop },
	{ (uint16_t)PROTO_ACTION_PAUSE, collect_pause },
	{ (uint16_t)PROTO_ACTION_UNPAUSE, collect_unpause },
	{ (uint16_t)PROTO_ACTION_TRACE_MODE, collect_trace },
	{ (uint16_t)PROTO_ACTION_TRACE_TARGET, collect_trace },
};

/* Movement, harvest, pickup, drop, deposit, and withdraw. A unit is
 * not a game master, so those collectors stay on the player walk.
 */
static int unit_action(uint16_t action_id)
{
	return action_id == (uint16_t)PROTO_ACTION_W ||
	       action_id == (uint16_t)PROTO_ACTION_A ||
	       action_id == (uint16_t)PROTO_ACTION_S ||
	       action_id == (uint16_t)PROTO_ACTION_D ||
	       action_id == (uint16_t)PROTO_ACTION_HARVEST ||
	       action_id == (uint16_t)PROTO_ACTION_PICKUP ||
	       action_id == (uint16_t)PROTO_ACTION_DROP ||
	       action_id == (uint16_t)PROTO_ACTION_DEPOSIT ||
	       action_id == (uint16_t)PROTO_ACTION_WITHDRAW;
}

static int unit_body(const struct ecs_world *w, uint32_t slot)
{
	if (slot >= ECS_MAX || w->sparse[slot] == ECS_NONE)
		return 0;
	if (w->caste_id[slot] < 1)
		return 0;
	if ((w->mask[slot] & ECS_PLAYER) != 0)
		return 0;
	if ((w->mask[slot] & (ECS_VITALS | ECS_IDENTITY | ECS_POS)) !=
	    (ECS_VITALS | ECS_IDENTITY | ECS_POS))
		return 0;
	return w->ident_actor[slot] != 0;
}

static void afford_one(struct ecs_world *w, uint32_t slot, uint64_t actor_id, int unit)
{
	struct proto_map6_afford_actor *actor;
	uint32_t r;

	if (afford_map.actor_count >= afford_actor_limit)
		return;
	actor = &afford_map.actors[afford_map.actor_count];
	memset(actor, 0, sizeof *actor);
	actor->actor_id = actor_id;
	for (r = 0; r < (uint32_t)(sizeof afford_regs / sizeof afford_regs[0]); r++) {
		struct proto_map6_afford_action *act;
		uint32_t n = 0;

		if (unit && !unit_action(afford_regs[r].action_id))
			continue;
		if (actor->action_count >= PROTO_MAP6_AFFORD_ACTIONS)
			break;
		if (paused &&
		    afford_regs[r].action_id != (uint16_t)PROTO_ACTION_UNPAUSE &&
		    afford_regs[r].action_id != (uint16_t)PROTO_ACTION_TRACE_MODE &&
		    afford_regs[r].action_id != (uint16_t)PROTO_ACTION_TRACE_TARGET &&
		    !gm_edit(afford_regs[r].action_id))
			continue;
		act = &actor->actions[actor->action_count];
		afford_regs[r].collect(w, slot, act->targets, &n);
		if (n == 0)
			continue;
		act->action_id = afford_regs[r].action_id;
		act->target_count = (uint16_t)n;
		actor->action_count++;
	}
	if (actor->action_count == 0)
		memset(actor, 0, sizeof *actor);
	else
		afford_map.actor_count++;
}

static void afford_rebuild(struct ecs_world *w)
{
	uint32_t i;
	int stale = afford_dirty;

	memset(&afford_map, 0, sizeof afford_map);
	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];

		if ((w->mask[slot] & (ECS_PLAYER | ECS_POS)) != (ECS_PLAYER | ECS_POS))
			continue;
		/* Death leaves ECS_PLAYER set so a later destroy can
		 * close the account. A corpse is offered nothing.
		 */
		if ((w->mask[slot] & ECS_KIND) != 0 &&
		    (w->kind[slot] == RULESET6_KIND_DEAD_PLAYER ||
		     w->kind[slot] == RULESET6_KIND_DEAD_UNIT))
			continue;
		afford_one(w, slot, w->account[slot], 0);
	}
	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];

		if (!unit_body(w, slot))
			continue;
		afford_one(w, slot, w->ident_actor[slot], 1);
	}
	/* The tick rebuilds whether or not a mutation set the flag.
	 * The read keeps that store live. The rebuild then clears it.
	 */
	(void)stale;
	afford_dirty = 0;
}

static int afford_listed(uint64_t actor_id, uint16_t action_id, uint64_t entity, int32_t x,
			 int32_t y)
{
	uint32_t a;

	for (a = 0; a < afford_map.actor_count && a < PROTO_MAP6_AFFORD_ACTORS; a++) {
		const struct proto_map6_afford_actor *actor = &afford_map.actors[a];
		uint32_t i;

		if (actor->actor_id != actor_id)
			continue;
		for (i = 0; i < actor->action_count && i < PROTO_MAP6_AFFORD_ACTIONS; i++) {
			const struct proto_map6_afford_action *act = &actor->actions[i];
			uint32_t t;

			if (act->action_id != action_id)
				continue;
			for (t = 0; t < act->target_count && t < PROTO_MAP6_AFFORD_TARGETS; t++) {
				const struct proto_afford_target *tg = &act->targets[t];

				if (tg->entity_id == entity && tg->x == x && tg->y == y)
					return 1;
			}
		}
	}
	return 0;
}

/* Entity pair in the published set. entity 0 is a cell, so a
 * harvest or deposit with no target id is absent.
 */
static int afford_has(uint64_t actor_id, uint16_t action_id, uint64_t entity)
{
	uint32_t a;

	if (entity == 0)
		return 0;
	for (a = 0; a < afford_map.actor_count && a < PROTO_MAP6_AFFORD_ACTORS; a++) {
		const struct proto_map6_afford_actor *actor = &afford_map.actors[a];
		uint32_t i;

		if (actor->actor_id != actor_id)
			continue;
		for (i = 0; i < actor->action_count && i < PROTO_MAP6_AFFORD_ACTIONS; i++) {
			const struct proto_map6_afford_action *act = &actor->actions[i];
			uint32_t t;

			if (act->action_id != action_id)
				continue;
			for (t = 0; t < act->target_count && t < PROTO_MAP6_AFFORD_TARGETS; t++) {
				if (act->targets[t].entity_id == entity)
					return 1;
			}
		}
	}
	return 0;
}

static struct proto_map6_tail *tail_of(struct proto_map6_chunk *chunk)
{
	unsigned char *base = (unsigned char *)chunk;
	size_t off = sizeof *chunk +
		     (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
		     (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map_object);

	return (struct proto_map6_tail *)(base + off);
}

static struct proto_map6_publish *publish_block(struct proto_map6_chunk *chunk)
{
	struct proto_map6_tail *tail = tail_of(chunk);
	struct proto_map6_pub *pubs = (struct proto_map6_pub *)(tail + 1);
	struct proto_map6_result *results =
		(struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
	struct proto_map6_cargos *cargos =
		(struct proto_map6_cargos *)(results + PROTO_MAP6_RESULT_CAP);

	return (struct proto_map6_publish *)(cargos + 1);
}

static uint32_t name_pad(uint16_t len)
{
	return (4u - ((uint32_t)len % 4u)) % 4u;
}

static int emit_op(uint32_t *used, uint32_t *count, uint16_t code, const void *body,
		   uint32_t n)
{
	struct proto_delta_op hdr;

	if (*used > PROTO_DELTA_MAX || n > PROTO_DELTA_MAX - *used ||
	    sizeof hdr > PROTO_DELTA_MAX - *used - n)
		return -1;
	memset(&hdr, 0, sizeof hdr);
	hdr.code = code;
	hdr.nbytes = n;
	memcpy(delta_ops + *used, &hdr, sizeof hdr);
	*used += (uint32_t)sizeof hdr;
	if (n != 0 && body != NULL)
		memcpy(delta_ops + *used, body, n);
	*used += n;
	(*count)++;
	return 0;
}

static int emit_object(uint32_t *used, uint32_t *count, uint16_t code,
		       const struct proto_map_object *obj, uint16_t name_len, const char *name)
{
	uint8_t body[sizeof(struct proto_map_object) + 4u + PROTO_MAP6_NAME_MAX + 3u];
	uint16_t reserved = 0;
	uint32_t pad;
	uint32_t n;

	if (name_len > PROTO_MAP6_NAME_MAX)
		name_len = (uint16_t)PROTO_MAP6_NAME_MAX;
	pad = name_pad(name_len);
	n = (uint32_t)sizeof *obj + 4u + name_len + pad;
	if (n > sizeof body)
		return -1;
	memset(body, 0, n);
	memcpy(body, obj, sizeof *obj);
	memcpy(body + sizeof *obj, &name_len, sizeof name_len);
	memcpy(body + sizeof *obj + sizeof name_len, &reserved, sizeof reserved);
	if (name_len != 0 && name != NULL)
		memcpy(body + sizeof *obj + 4u, name, name_len);
	return emit_op(used, count, code, body, n);
}

static int emit_afford(uint32_t *used, uint32_t *count, uint16_t code, uint64_t actor,
		       uint16_t action, uint16_t target_count,
		       const struct proto_afford_target *targets)
{
	uint8_t body[16u + PROTO_MAP6_AFFORD_TARGETS * sizeof(struct proto_afford_target)];
	struct proto_delta_afford {
		uint64_t actor_id;
		uint16_t action_id;
		uint16_t target_count;
		uint32_t reserved;
	} hdr;
	uint32_t n;

	if (target_count > PROTO_MAP6_AFFORD_TARGETS)
		return -1;
	memset(&hdr, 0, sizeof hdr);
	hdr.actor_id = actor;
	hdr.action_id = action;
	hdr.target_count = target_count;
	n = (uint32_t)sizeof hdr + (uint32_t)target_count * (uint32_t)sizeof *targets;
	if (n > sizeof body)
		return -1;
	memset(body, 0, n);
	memcpy(body, &hdr, sizeof hdr);
	if (target_count != 0 && targets != NULL)
		memcpy(body + sizeof hdr, targets, (size_t)target_count * sizeof *targets);
	return emit_op(used, count, code, body, n);
}

static int emit_afford_remove(uint32_t *used, uint32_t *count, uint64_t actor, uint16_t action)
{
	struct proto_delta_afford_remove {
		uint64_t actor_id;
		uint16_t action_id;
		uint16_t reserved0;
		uint32_t reserved1;
	} body;

	memset(&body, 0, sizeof body);
	body.actor_id = actor;
	body.action_id = action;
	return emit_op(used, count, (uint16_t)PROTO_DELTA_AFFORD_REMOVE, &body,
		       (uint32_t)sizeof body);
}

/* Wire prefix is 28 bytes. The name follows name_len with no tail
 * padding from the C struct.
 */
static int emit_cargo(uint32_t *used, uint32_t *count, uint16_t code, uint64_t account,
		      const struct proto_map6_cargo_item *item)
{
	uint8_t body[28u + PROTO_MAP6_NAME_MAX + 3u];
	uint16_t name_len;
	uint16_t reserved = 0;
	uint32_t designation;
	int32_t quantity;
	uint64_t object_id;
	uint32_t pad;
	uint32_t n;

	name_len = item->name_len;
	if (name_len > PROTO_MAP6_NAME_MAX)
		name_len = (uint16_t)PROTO_MAP6_NAME_MAX;
	pad = name_pad(name_len);
	n = 28u + name_len + pad;
	if (n > sizeof body)
		return -1;
	memset(body, 0, n);
	object_id = item->object_id;
	designation = item->designation_id;
	quantity = item->quantity;
	memcpy(body + 0, &account, 8);
	memcpy(body + 8, &object_id, 8);
	memcpy(body + 16, &designation, 4);
	memcpy(body + 20, &quantity, 4);
	memcpy(body + 24, &name_len, 2);
	memcpy(body + 26, &reserved, 2);
	if (name_len != 0)
		memcpy(body + 28, item->name, name_len);
	return emit_op(used, count, code, body, n);
}

static int emit_cargo_remove(uint32_t *used, uint32_t *count, uint64_t account, uint64_t object_id)
{
	struct proto_delta_cargo_remove {
		uint64_t account_id;
		uint64_t object_id;
	} body;

	body.account_id = account;
	body.object_id = object_id;
	return emit_op(used, count, (uint16_t)PROTO_DELTA_CARGO_REMOVE, &body,
		       (uint32_t)sizeof body);
}

static const struct proto_map6_cargos *cargos_of(const struct proto_map6_chunk *chunk)
{
	const struct proto_map6_tail *tail = tail_of((struct proto_map6_chunk *)chunk);
	const struct proto_map6_pub *pubs = (const struct proto_map6_pub *)(tail + 1);
	const struct proto_map6_result *results =
		(const struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);

	return (const struct proto_map6_cargos *)(results + PROTO_MAP6_RESULT_CAP);
}

static size_t full_estimate(const struct proto_map6_chunk *chunk)
{
	const struct proto_map6_tail *tail = tail_of((struct proto_map6_chunk *)chunk);
	const struct proto_map6_pub *pubs = (const struct proto_map6_pub *)(tail + 1);
	const struct proto_map6_affords *affords = &afford_map;
	const struct proto_map6_cargos *cargos = cargos_of(chunk);
	size_t est = sizeof(struct proto_view_snapshot);
	size_t cargo_best = sizeof(struct proto_view_cargo);
	uint32_t i;

	est += (size_t)chunk->cell_count * sizeof(struct proto_map6_cell);
	est += (size_t)chunk->object_count * sizeof(struct proto_map_object);
	est += sizeof(struct proto_view_names);
	for (i = 0; i < tail->pub_count && i < PROTO_MAP6_OBJECT_CAP; i++) {
		uint16_t len = pubs[i].name_len;

		if (len == 0 || len > PROTO_MAP6_NAME_MAX)
			continue;
		est += sizeof(struct proto_view_name) + len + name_pad(len);
	}
	est += sizeof(struct proto_view_affords);
	for (i = 0; i < affords->actor_count && i < PROTO_MAP6_AFFORD_ACTORS; i++) {
		const struct proto_map6_afford_actor *actor = &affords->actors[i];
		uint32_t a;
		uint32_t n = actor->action_count;

		est += sizeof(struct proto_view_afford_actor);
		if (n > PROTO_MAP6_AFFORD_ACTIONS)
			n = PROTO_MAP6_AFFORD_ACTIONS;
		for (a = 0; a < n; a++) {
			uint16_t targets = actor->actions[a].target_count;

			if (targets > PROTO_MAP6_AFFORD_TARGETS)
				targets = PROTO_MAP6_AFFORD_TARGETS;
			est += sizeof(struct proto_view_afford_action) +
			       (size_t)targets * sizeof(struct proto_afford_target);
		}
	}
	for (i = 0; i < cargos->pack_count && i < PROTO_MAP6_CARGO_PACKS; i++) {
		const struct proto_map6_cargo_pack *pack = &cargos->packs[i];
		size_t one = sizeof(struct proto_view_cargo);
		uint32_t k;
		uint32_t n = pack->count;

		if (n > PROTO_MAP6_CARGO_CAP)
			n = PROTO_MAP6_CARGO_CAP;
		for (k = 0; k < n; k++) {
			uint16_t len = pack->items[k].name_len;

			if (len > PROTO_MAP6_NAME_MAX)
				len = (uint16_t)PROTO_MAP6_NAME_MAX;
			one += sizeof(struct proto_view_cargo_item) + len + name_pad(len);
		}
		if (one > cargo_best)
			cargo_best = one;
	}
	est += cargo_best;
	est += sizeof(struct proto_view_actions);
	return est;
}

static int names_equal(uint16_t alen, const char *a, uint16_t blen, const char *b)
{
	if (alen > PROTO_MAP6_NAME_MAX)
		alen = (uint16_t)PROTO_MAP6_NAME_MAX;
	if (blen > PROTO_MAP6_NAME_MAX)
		blen = (uint16_t)PROTO_MAP6_NAME_MAX;
	if (alen != blen)
		return 0;
	if (alen == 0)
		return 1;
	return memcmp(a, b, alen) == 0;
}

static int object_carried(const struct proto_map_object *obj)
{
	return (obj->flags & (uint32_t)PROTO_OBJECT_CARRIED) != 0;
}

static int find_id(const struct proto_map_object *objs, uint32_t n, uint64_t id)
{
	uint32_t i;

	for (i = 0; i < n && i < PROTO_MAP6_OBJECT_CAP; i++) {
		if (objs[i].object_id == id)
			return (int)i;
	}
	return -1;
}

static int diff_objects(const struct proto_map6_chunk *chunk, uint32_t *used, uint32_t *count)
{
	const struct proto_map6_cell *cells =
		(const struct proto_map6_cell *)(chunk + 1);
	const struct proto_map_object *objects =
		(const struct proto_map_object *)((const unsigned char *)cells +
						  (size_t)chunk->cell_count * sizeof *cells);
	const struct proto_map6_tail *tail = tail_of((struct proto_map6_chunk *)chunk);
	const struct proto_map6_pub *pubs = (const struct proto_map6_pub *)(tail + 1);
	uint8_t seen[PROTO_MAP6_OBJECT_CAP];
	uint32_t i;
	uint32_t n = chunk->object_count;

	if (n > PROTO_MAP6_OBJECT_CAP)
		return -1;
	memset(seen, 0, sizeof seen);
	for (i = 0; i < n; i++) {
		int old = find_id(shadow.objects, shadow.object_count, objects[i].object_id);
		uint16_t name_len = 0;
		const char *name = NULL;

		if (i < tail->pub_count && i < PROTO_MAP6_OBJECT_CAP) {
			name_len = pubs[i].name_len;
			name = pubs[i].name;
		}
		/* A carried body is not a map object. Pickup removes it
		 * once. Later steps of the holder do not emit it again.
		 * A drop is an ordinary replace, which the client adds.
		 */
		if (object_carried(&objects[i])) {
			if (old >= 0) {
				struct proto_delta_id {
					uint64_t object_id;
				} body;

				seen[old] = 1;
				if (!object_carried(&shadow.objects[old])) {
					body.object_id = objects[i].object_id;
					if (emit_op(used, count, (uint16_t)PROTO_DELTA_OBJECT_REMOVE,
						    &body, (uint32_t)sizeof body) != 0)
						return -1;
				}
			}
			continue;
		}
		if (old < 0) {
			if (emit_object(used, count, (uint16_t)PROTO_DELTA_OBJECT_ADD, &objects[i],
					name_len, name) != 0)
				return -1;
			continue;
		}
		seen[old] = 1;
		if (memcmp(&objects[i], &shadow.objects[old], sizeof objects[i]) == 0 &&
		    names_equal(name_len, name, shadow.name_len[old], shadow.name[old]))
			continue;
		if (emit_object(used, count, (uint16_t)PROTO_DELTA_OBJECT_REPLACE, &objects[i],
				name_len, name) != 0)
			return -1;
	}
	for (i = 0; i < shadow.object_count && i < PROTO_MAP6_OBJECT_CAP; i++) {
		struct proto_delta_id {
			uint64_t object_id;
		} body;

		if (seen[i])
			continue;
		body.object_id = shadow.objects[i].object_id;
		if (emit_op(used, count, (uint16_t)PROTO_DELTA_OBJECT_REMOVE, &body,
			    (uint32_t)sizeof body) != 0)
			return -1;
	}
	return 0;
}

static const struct proto_map6_afford_actor *find_actor(const struct proto_map6_affords *map,
							uint64_t actor_id)
{
	uint32_t i;
	uint32_t n = map->actor_count;

	if (n > PROTO_MAP6_AFFORD_ACTORS)
		n = PROTO_MAP6_AFFORD_ACTORS;
	for (i = 0; i < n; i++) {
		if (map->actors[i].actor_id == actor_id)
			return &map->actors[i];
	}
	return NULL;
}

static int find_action(const struct proto_map6_afford_actor *actor, uint16_t action_id)
{
	uint32_t i;
	uint32_t n = actor->action_count;

	if (n > PROTO_MAP6_AFFORD_ACTIONS)
		n = PROTO_MAP6_AFFORD_ACTIONS;
	for (i = 0; i < n; i++) {
		if (actor->actions[i].action_id == action_id)
			return (int)i;
	}
	return -1;
}

static int actions_equal(const struct proto_map6_afford_action *a,
			 const struct proto_map6_afford_action *b)
{
	uint16_t n = a->target_count;

	if (a->action_id != b->action_id || n != b->target_count)
		return 0;
	if (n > PROTO_MAP6_AFFORD_TARGETS)
		return 0;
	if (n == 0)
		return 1;
	return memcmp(a->targets, b->targets, (size_t)n * sizeof a->targets[0]) == 0;
}

static int emit_actor_removes(uint32_t *used, uint32_t *count,
			      const struct proto_map6_afford_actor *actor)
{
	uint32_t i;
	uint32_t n = actor->action_count;

	if (n > PROTO_MAP6_AFFORD_ACTIONS)
		n = PROTO_MAP6_AFFORD_ACTIONS;
	for (i = 0; i < n; i++) {
		if (emit_afford_remove(used, count, actor->actor_id,
				       actor->actions[i].action_id) != 0)
			return -1;
	}
	return 0;
}

static int diff_affords(const struct proto_map6_chunk *chunk, uint32_t *used, uint32_t *count)
{
	const struct proto_map6_affords *now = &afford_map;

	(void)chunk;
	uint8_t seen[PROTO_MAP6_AFFORD_ACTORS];
	uint32_t i;
	uint32_t n = now->actor_count;

	if (n > PROTO_MAP6_AFFORD_ACTORS || shadow.affords.actor_count > PROTO_MAP6_AFFORD_ACTORS)
		return -1;
	memset(seen, 0, sizeof seen);
	for (i = 0; i < n; i++) {
		const struct proto_map6_afford_actor *actor = &now->actors[i];
		const struct proto_map6_afford_actor *old = find_actor(&shadow.affords, actor->actor_id);
		uint8_t acted[PROTO_MAP6_AFFORD_ACTIONS];
		uint32_t a;
		uint32_t an = actor->action_count;
		uint32_t s;

		if (an > PROTO_MAP6_AFFORD_ACTIONS)
			return -1;
		if (old == NULL) {
			for (a = 0; a < an; a++) {
				const struct proto_map6_afford_action *act = &actor->actions[a];

				if (act->target_count > PROTO_MAP6_AFFORD_TARGETS)
					return -1;
				if (emit_afford(used, count, (uint16_t)PROTO_DELTA_AFFORD_ADD,
						actor->actor_id, act->action_id, act->target_count,
						act->targets) != 0)
					return -1;
			}
			continue;
		}
		for (s = 0; s < shadow.affords.actor_count; s++) {
			if (shadow.affords.actors[s].actor_id == actor->actor_id) {
				seen[s] = 1;
				break;
			}
		}
		memset(acted, 0, sizeof acted);
		for (a = 0; a < an; a++) {
			const struct proto_map6_afford_action *act = &actor->actions[a];
			int slot;

			if (act->target_count > PROTO_MAP6_AFFORD_TARGETS)
				return -1;
			slot = find_action(old, act->action_id);
			if (slot < 0) {
				if (emit_afford(used, count, (uint16_t)PROTO_DELTA_AFFORD_ADD,
						actor->actor_id, act->action_id, act->target_count,
						act->targets) != 0)
					return -1;
				continue;
			}
			acted[slot] = 1;
			if (actions_equal(act, &old->actions[slot]))
				continue;
			if (emit_afford(used, count, (uint16_t)PROTO_DELTA_AFFORD_REPLACE,
					actor->actor_id, act->action_id, act->target_count,
					act->targets) != 0)
				return -1;
		}
		an = old->action_count;
		if (an > PROTO_MAP6_AFFORD_ACTIONS)
			an = PROTO_MAP6_AFFORD_ACTIONS;
		for (a = 0; a < an; a++) {
			if (acted[a])
				continue;
			if (emit_afford_remove(used, count, old->actor_id,
					       old->actions[a].action_id) != 0)
				return -1;
		}
	}
	for (i = 0; i < shadow.affords.actor_count; i++) {
		if (seen[i])
			continue;
		if (emit_actor_removes(used, count, &shadow.affords.actors[i]) != 0)
			return -1;
	}
	return 0;
}

static const struct proto_map6_cargo_pack *find_pack(const struct proto_map6_cargos *cargos,
						     uint64_t account)
{
	uint32_t i;
	uint32_t n = cargos->pack_count;

	if (n > PROTO_MAP6_CARGO_PACKS)
		n = PROTO_MAP6_CARGO_PACKS;
	for (i = 0; i < n; i++) {
		if (cargos->packs[i].account_id == account)
			return &cargos->packs[i];
	}
	return NULL;
}

static int find_item(const struct proto_map6_cargo_pack *pack, uint64_t object_id)
{
	uint32_t i;
	uint32_t n = pack->count;

	if (n > PROTO_MAP6_CARGO_CAP)
		n = PROTO_MAP6_CARGO_CAP;
	for (i = 0; i < n; i++) {
		if (pack->items[i].object_id == object_id)
			return (int)i;
	}
	return -1;
}

static int cargo_same(const struct proto_map6_cargo_item *a, const struct proto_map6_cargo_item *b)
{
	if (a->object_id != b->object_id || a->designation_id != b->designation_id ||
	    a->quantity != b->quantity)
		return 0;
	return names_equal(a->name_len, a->name, b->name_len, b->name);
}

static int emit_pack_removes(uint32_t *used, uint32_t *count,
			     const struct proto_map6_cargo_pack *pack)
{
	uint32_t i;
	uint32_t n = pack->count;

	if (n > PROTO_MAP6_CARGO_CAP)
		n = PROTO_MAP6_CARGO_CAP;
	for (i = 0; i < n; i++) {
		if (emit_cargo_remove(used, count, pack->account_id, pack->items[i].object_id) != 0)
			return -1;
	}
	return 0;
}

static int diff_cargos(const struct proto_map6_chunk *chunk, uint32_t *used, uint32_t *count)
{
	const struct proto_map6_cargos *now = cargos_of(chunk);
	uint8_t seen[PROTO_MAP6_CARGO_PACKS];
	uint32_t i;
	uint32_t n = now->pack_count;

	if (n > PROTO_MAP6_CARGO_PACKS || shadow.cargos.pack_count > PROTO_MAP6_CARGO_PACKS)
		return -1;
	memset(seen, 0, sizeof seen);
	for (i = 0; i < n; i++) {
		const struct proto_map6_cargo_pack *pack = &now->packs[i];
		const struct proto_map6_cargo_pack *old = find_pack(&shadow.cargos, pack->account_id);
		uint8_t held[PROTO_MAP6_CARGO_CAP];
		uint32_t k;
		uint32_t kn = pack->count;
		uint32_t s;

		if (kn > PROTO_MAP6_CARGO_CAP)
			return -1;
		if (old == NULL) {
			for (k = 0; k < kn; k++) {
				if (emit_cargo(used, count, (uint16_t)PROTO_DELTA_CARGO_ADD,
					       pack->account_id, &pack->items[k]) != 0)
					return -1;
			}
			continue;
		}
		for (s = 0; s < shadow.cargos.pack_count; s++) {
			if (shadow.cargos.packs[s].account_id == pack->account_id) {
				seen[s] = 1;
				break;
			}
		}
		memset(held, 0, sizeof held);
		for (k = 0; k < kn; k++) {
			int slot = find_item(old, pack->items[k].object_id);

			if (slot < 0) {
				if (emit_cargo(used, count, (uint16_t)PROTO_DELTA_CARGO_ADD,
					       pack->account_id, &pack->items[k]) != 0)
					return -1;
				continue;
			}
			held[slot] = 1;
			if (cargo_same(&pack->items[k], &old->items[slot]))
				continue;
			if (emit_cargo(used, count, (uint16_t)PROTO_DELTA_CARGO_REPLACE,
				       pack->account_id, &pack->items[k]) != 0)
				return -1;
		}
		kn = old->count;
		if (kn > PROTO_MAP6_CARGO_CAP)
			kn = PROTO_MAP6_CARGO_CAP;
		for (k = 0; k < kn; k++) {
			if (held[k])
				continue;
			if (emit_cargo_remove(used, count, old->account_id,
					      old->items[k].object_id) != 0)
				return -1;
		}
	}
	for (i = 0; i < shadow.cargos.pack_count; i++) {
		if (seen[i])
			continue;
		if (emit_pack_removes(used, count, &shadow.cargos.packs[i]) != 0)
			return -1;
	}
	return 0;
}

static int encode_delta(const struct proto_map6_chunk *chunk, uint32_t *used, uint32_t *count)
{
	const struct proto_map6_cell *cells =
		(const struct proto_map6_cell *)(chunk + 1);
	uint32_t i;

	*used = 0;
	*count = 0;
	if (chunk->cell_count != shadow.cell_count || chunk->cell_count > PROTO_MAP6_CELL_CAP)
		return -1;
	for (i = 0; i < chunk->cell_count; i++) {
		if (memcmp(&cells[i], &shadow.cells[i], sizeof cells[i]) == 0)
			continue;
		if (emit_op(used, count, (uint16_t)PROTO_DELTA_CELL_REPLACE, &cells[i],
			    (uint32_t)sizeof cells[i]) != 0)
			return -1;
	}
	if (diff_objects(chunk, used, count) != 0 || diff_affords(chunk, used, count) != 0 ||
	    diff_cargos(chunk, used, count) != 0)
		return -1;
	return 0;
}

static void shadow_store(const struct proto_map6_chunk *chunk)
{
	const struct proto_map6_cell *cells = (const struct proto_map6_cell *)(chunk + 1);
	const struct proto_map_object *objects =
		(const struct proto_map_object *)((const unsigned char *)cells +
						  (size_t)chunk->cell_count * sizeof *cells);
	const struct proto_map6_tail *tail = tail_of((struct proto_map6_chunk *)chunk);
	const struct proto_map6_pub *pubs = (const struct proto_map6_pub *)(tail + 1);
	uint32_t n;
	uint32_t i;

	n = chunk->cell_count;
	if (n > PROTO_MAP6_CELL_CAP)
		n = PROTO_MAP6_CELL_CAP;
	shadow.cell_count = n;
	if (n != 0)
		memcpy(shadow.cells, cells, (size_t)n * sizeof shadow.cells[0]);
	n = chunk->object_count;
	if (n > PROTO_MAP6_OBJECT_CAP)
		n = PROTO_MAP6_OBJECT_CAP;
	shadow.object_count = n;
	if (n != 0)
		memcpy(shadow.objects, objects, (size_t)n * sizeof shadow.objects[0]);
	memset(shadow.name_len, 0, sizeof shadow.name_len);
	for (i = 0; i < n && i < tail->pub_count && i < PROTO_MAP6_OBJECT_CAP; i++) {
		uint16_t len = pubs[i].name_len;

		if (len > PROTO_MAP6_NAME_MAX)
			len = (uint16_t)PROTO_MAP6_NAME_MAX;
		shadow.name_len[i] = len;
		if (len != 0)
			memcpy(shadow.name[i], pubs[i].name, len);
	}
	memcpy(&shadow.affords, &afford_map, sizeof shadow.affords);
	memcpy(&shadow.cargos, cargos_of(chunk), sizeof shadow.cargos);
	shadow.world_version = tail->world_version;
	shadow.have = 1;
}

static void write_publish(struct ecs_world *w, struct proto_map6_chunk *chunk)
{
	struct proto_map6_publish *block = publish_block(chunk);
	uint32_t used = 0;
	uint32_t count = 0;
	int full = !shadow.have || publish_force_full;

	memset(block, 0, sizeof *block);
	block->world_version = w->world_version;
	block->base_world_version = shadow.have ? shadow.world_version : w->world_version;
	if (!full) {
		if (encode_delta(chunk, &used, &count) != 0 ||
		    (size_t)used >= full_estimate(chunk))
			full = 1;
	}
	if (full)
		block->kind = (uint32_t)PROTO_PUBLISH_FULL;
	else {
		block->kind = (uint32_t)PROTO_PUBLISH_DELTA;
		block->op_count = count;
		block->op_bytes = used;
		if (used != 0)
			memcpy(block->ops, delta_ops, used);
	}
	publish_force_full = 0;
	shadow_store(chunk);
}

static void fill_pack(const struct ecs_world *w, struct proto_map6_cargo_pack *pack, uint32_t slot,
		      uint64_t key)
{
	uint32_t count;
	uint32_t k;

	pack->account_id = key;
	pack->cap = PROTO_MAP6_CARGO_CAP;
	count = (w->mask[slot] & ECS_INV) ? w->inv_n[slot] : 0;
	if (count > PROTO_MAP6_CARGO_CAP)
		count = PROTO_MAP6_CARGO_CAP;
	pack->count = count;
	for (k = 0; k < count; k++) {
		struct proto_map6_cargo_item *it = &pack->items[k];
		uint32_t item = ecs_find(w, w->inv[slot][k]);

		it->object_id = w->inv[slot][k];
		if (item == ECS_NONE) {
			it->quantity = 1;
			continue;
		}
		if (w->mask[item] & ECS_KIND)
			it->designation_id = w->kind[item];
		it->quantity = (w->mask[item] & ECS_QTY) ? w->qty[item] : 1;
		if (w->mask[item] & ECS_NAME) {
			uint16_t len = w->name_len[item];

			if (len > PROTO_MAP6_NAME_MAX)
				len = PROTO_MAP6_NAME_MAX;
			it->name_len = len;
			if (len != 0)
				memcpy(it->name, w->name[item], len);
		}
	}
}

static void note_contacts(struct ecs_world *w);

/* A login, including a corpse that still holds the account, or any
 * body whose mind is still bound. Meat and a mindless bag are not.
 */
static int publishes_view(const struct ecs_world *w, uint32_t slot)
{
	if ((w->mask[slot] & ECS_PLAYER) != 0)
		return 1;
	if ((w->mask[slot] & (ECS_VITALS | ECS_IDENTITY)) != (ECS_VITALS | ECS_IDENTITY))
		return 0;
	return w->ident_actor[slot] != 0;
}

/* The positioned holder. A bag or a hall with no cell walks outward.
 * No positioned holder means the body stays out of the image.
 */
static int carrier_cell(const struct ecs_world *w, uint32_t slot, int32_t *x, int32_t *y)
{
	uint64_t id;
	uint32_t guard;

	id = w->id[slot];
	for (guard = 0; guard < ECS_MAX; guard++) {
		uint32_t holder = holder_of(w, id);

		if (holder == ECS_NONE || holder == slot)
			return 0;
		if ((w->mask[holder] & ECS_POS) != 0) {
			*x = w->x[holder];
			*y = w->y[holder];
			return 1;
		}
		id = w->id[holder];
		slot = holder;
	}
	return 0;
}

static void project_object(const struct ecs_world *w, uint32_t slot, int32_t x, int32_t y,
			   int carried, struct proto_map_object *obj, struct proto_map6_pub *pub)
{
	memset(obj, 0, sizeof *obj);
	memset(pub, 0, sizeof *pub);
	obj->object_id = w->id[slot];
	obj->x = x;
	obj->y = y;
	obj->designation_id = (w->mask[slot] & ECS_KIND) ? w->kind[slot] : 0;
	if (carried)
		obj->flags |= (uint32_t)PROTO_OBJECT_CARRIED;
	if (actor_gm(w, slot))
		obj->flags |= (uint32_t)PROTO_OBJECT_GM;
	pub->object_id = obj->object_id;
	pub->x = x;
	pub->y = y;
	pub->designation_id = obj->designation_id;
	pub->quantity = (w->mask[slot] & ECS_QTY) ? w->qty[slot] : INT32_MIN;
	pub->capacity = (w->mask[slot] & ECS_CAP) ? w->capv[slot] : INT32_MIN;
	pub->inventory_count = (w->mask[slot] & ECS_INV) ? w->inv_n[slot] : 0;
	pub->inventory_cap = (w->mask[slot] & ECS_INV) ? ECS_INV_CAP : 0;
	pub->account_id = (w->mask[slot] & ECS_PLAYER) ? w->account[slot] : 0;
	if ((w->mask[slot] & ECS_PLAYER) != 0 || unit_body(w, slot))
		pub->agent_version = w->agent_version[slot];
	obj->caste_id = w->caste_id[slot];
	if ((w->mask[slot] & (ECS_VITALS | ECS_IDENTITY)) == (ECS_VITALS | ECS_IDENTITY)) {
		obj->agent_mark = 1;
		obj->health = w->health[slot];
		obj->thirst = w->thirst[slot];
		obj->hunger = w->hunger[slot];
		obj->actor_id = w->ident_actor[slot];
	}
	if (w->mask[slot] & ECS_NAME) {
		pub->name_len = w->name_len[slot];
		memcpy(pub->name, w->name[slot], pub->name_len);
	}
}

static void project(struct ecs_world *w, struct proto_map6_chunk *chunk)
{
	struct proto_map6_cell *cells;
	struct proto_map_object *objects;
	struct proto_map6_tail *tail;
	struct proto_map6_pub *pubs;
	struct proto_map6_result *results;
	uint32_t nobj = 0;
	uint32_t i;
	uint32_t nres;

	cells = (struct proto_map6_cell *)(chunk + 1);
	objects = (struct proto_map_object *)((unsigned char *)cells +
					      (size_t)w->cell_count * sizeof *cells);
	chunk->magic = PROTO_MAP6_MAGIC;
	chunk->version = (uint16_t)PROTO_MAP6_VERSION;
	chunk->reserved0 = 0;
	chunk->flags = 0;
	if (paused)
		chunk->flags |= (uint32_t)PROTO_MAP_PAUSED;
	if (pause_mode == 2)
		chunk->flags |= (uint32_t)PROTO_MAP_PAUSE_GM;
	if (pause_mode == 1)
		chunk->flags |= (uint32_t)PROTO_MAP_PAUSE_ANY;
	if (trace_config)
		chunk->flags |= (uint32_t)PROTO_MAP_TRACE;
	chunk->generation = w->generation;
	chunk->world_gen = w->world_gen;
	chunk->reserved1 = 0;
	chunk->cell_count = w->cell_count;
	memcpy(cells, w->cells, (size_t)w->cell_count * sizeof *cells);
	tail = tail_of(chunk);
	pubs = (struct proto_map6_pub *)(tail + 1);
	results = (struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];

		if ((w->mask[slot] & ECS_POS) == 0)
			continue;
		if (nobj >= PROTO_MAP6_OBJECT_CAP)
			break;
		project_object(w, slot, w->x[slot], w->y[slot], 0, &objects[nobj], &pubs[nobj]);
		nobj++;
	}
	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];
		int32_t x;
		int32_t y;

		if ((w->mask[slot] & ECS_POS) != 0 || !publishes_view(w, slot))
			continue;
		if (!carrier_cell(w, slot, &x, &y))
			continue;
		if (nobj >= PROTO_MAP6_OBJECT_CAP)
			break;
		project_object(w, slot, x, y, 1, &objects[nobj], &pubs[nobj]);
		nobj++;
	}
	if (nobj < PROTO_MAP6_OBJECT_CAP) {
		memset(objects + nobj, 0,
		       (size_t)(PROTO_MAP6_OBJECT_CAP - nobj) * sizeof *objects);
		memset(pubs + nobj, 0,
		       (size_t)(PROTO_MAP6_OBJECT_CAP - nobj) * sizeof *pubs);
	}
	chunk->object_count = nobj;
	tail->sim_tick = w->sim_tick;
	tail->world_version = w->world_version;
	tail->pub_count = nobj;
	nres = w->result_n;
	if (nres > PROTO_MAP6_RESULT_CAP)
		nres = PROTO_MAP6_RESULT_CAP;
	tail->result_count = nres;
	memset(results, 0, sizeof(struct proto_map6_result) * PROTO_MAP6_RESULT_CAP);
	if (nres != 0)
		memcpy(results, w->results, (size_t)nres * sizeof *results);
	{
		struct proto_map6_cargos *cargos;
		uint32_t packs = 0;
		uint32_t pass;

		cargos = (struct proto_map6_cargos *)(results + PROTO_MAP6_RESULT_CAP);
		memset(cargos, 0, sizeof *cargos);
		for (pass = 0; pass < 4u && packs < PROTO_MAP6_CARGO_PACKS; pass++) {
			for (i = 0; i < w->n && packs < PROTO_MAP6_CARGO_PACKS; i++) {
				uint32_t slot = w->dense[i];
				uint32_t kind = (w->mask[slot] & ECS_KIND) ? w->kind[slot] : 0;

				if (pass == 0) {
					if ((w->mask[slot] & ECS_PLAYER) == 0)
						continue;
					fill_pack(w, &cargos->packs[packs], slot, w->account[slot]);
					packs++;
					continue;
				}
				if (pass == 1) {
					if (!unit_body(w, slot) || (w->mask[slot] & ECS_INV) == 0)
						continue;
					fill_pack(w, &cargos->packs[packs], slot,
						  w->ident_actor[slot]);
					packs++;
					continue;
				}
				if (pass == 2 && kind != RULESET6_KIND_HALL)
					continue;
				if (pass == 3 && kind != RULESET6_KIND_BAG)
					continue;
				if (pass >= 2) {
					fill_pack(w, &cargos->packs[packs], slot,
						  proto_cargo_container_key(w->id[slot]));
					packs++;
				}
			}
		}
		cargos->pack_count = packs;
	}
	note_contacts(w);
}

static void push_result(struct ecs_world *w, const struct proto_action *slot,
			uint16_t code, uint32_t detail);

#ifdef RULESET6_TEST
#define RULESET6_TEST_EVENT_CAP 64u
static struct sim_event test_events[RULESET6_TEST_EVENT_CAP];
static uint32_t test_event_n;
#endif

/* The ruleset reports the fact. Rank and the history cutoff are
 * the simulation's. A zero rank is not a fact.
 */
static void emit_log(struct sim_event *ev)
{
	if (ev == NULL)
		return;
#ifdef RULESET6_TEST
	if (test_event_n < RULESET6_TEST_EVENT_CAP)
		test_events[test_event_n++] = *ev;
#endif
	if (log_fn == NULL)
		return;
	if (sim_event_rank(ev) <= 0)
		return;
	log_fn(ev);
}

static void stamp_event(struct sim_event *ev, const struct ecs_world *w)
{
	ev->sim_tick = w->sim_tick;
	ev->generation = w->generation;
	ev->world_version = w->world_version;
}

static void put_detail(struct sim_event *ev, const char *text)
{
	int n;

	if (text == NULL)
		return;
	n = snprintf(ev->detail, sizeof ev->detail, "%s", text);
	if (n > 0 && (size_t)n < sizeof ev->detail)
		ev->have_detail = 1;
}

/* Kind of an entity that is still in the world. A missing slot or
 * a zero designation leaves the column null. */
static void put_target_kind(struct ecs_world *w, struct sim_event *ev, uint64_t entity)
{
	uint32_t slot;

	if (entity == 0)
		return;
	slot = ecs_find(w, entity);
	if (slot == ECS_NONE || w->kind[slot] == 0)
		return;
	ev->target_kind = w->kind[slot];
	ev->have_target_kind = 1;
}

static void put_entity_kind(struct ecs_world *w, struct sim_event *ev, uint64_t entity)
{
	uint32_t slot;

	if (entity == 0)
		return;
	slot = ecs_find(w, entity);
	if (slot == ECS_NONE || (w->mask[slot] & ECS_KIND) == 0 || w->kind[slot] == 0)
		return;
	ev->entity_kind = w->kind[slot];
	ev->have_entity_kind = 1;
}

/* Caste and cell of the writer. A player leaves caste unset. */
static void put_writer(struct ecs_world *w, struct sim_event *ev, uint64_t actor)
{
	uint32_t slot;

	slot = actor_body(w, actor);
	if (slot == ECS_NONE)
		return;
	if (unit_body(w, slot) && w->caste_id[slot] != 0) {
		ev->caste_id = w->caste_id[slot];
		ev->have_caste = 1;
	}
	if ((w->mask[slot] & ECS_POS) != 0) {
		ev->x = w->x[slot];
		ev->y = w->y[slot];
		ev->have_xy = 1;
	}
}

static void note_body(struct ecs_world *w, struct sim_event *ev, uint64_t actor, uint64_t entity,
		      uint64_t other)
{
	if (actor != 0) {
		ev->actor_id = actor;
		ev->have_actor = 1;
	}
	if (entity != 0) {
		ev->entity_id = entity;
		ev->have_entity = 1;
		put_entity_kind(w, ev, entity);
	}
	if (other != 0) {
		ev->target_id = other;
		ev->have_target = 1;
		put_target_kind(w, ev, other);
	}
}

static void note_created(struct ecs_world *w, uint64_t actor, uint64_t entity, uint64_t other,
			 const char *why)
{
	struct sim_event ev;

	bump_world(w);
	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_ENTITY_CREATED;
	note_body(w, &ev, actor, entity, other);
	put_detail(&ev, why);
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void note_destroyed(struct ecs_world *w, uint64_t actor, uint64_t entity, uint64_t other,
			   const char *why)
{
	struct sim_event ev;

	bump_world(w);
	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_ENTITY_DESTROYED;
	note_body(w, &ev, actor, entity, other);
	put_detail(&ev, why);
	stamp_event(&ev, w);
	emit_log(&ev);
}

/* A game-master destroy. The actor is the GM mind and the entity is
 * the GM body. The deleted object is the target. Amount is the stored
 * quantity, or 1 when the entity has none. The cell is the GM cell.
 * Held items are logged by destroy_tree before this slot is removed.
 */
static void note_gm_destroyed(struct ecs_world *w, uint32_t slot, uint64_t actor)
{
	struct sim_event ev;
	uint32_t who;

	if (slot >= ECS_MAX || w->sparse[slot] == ECS_NONE)
		return;
	bump_world(w);
	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_ENTITY_DESTROYED;
	who = actor_body(w, actor);
	if (actor != 0) {
		ev.actor_id = actor;
		ev.have_actor = 1;
	}
	if (who != ECS_NONE) {
		ev.entity_id = w->id[who];
		ev.have_entity = 1;
		put_entity_kind(w, &ev, ev.entity_id);
		if ((w->mask[who] & ECS_POS) != 0) {
			ev.x = w->x[who];
			ev.y = w->y[who];
			ev.have_xy = 1;
		}
	}
	ev.target_id = w->id[slot];
	ev.have_target = 1;
	if ((w->mask[slot] & ECS_KIND) != 0 && w->kind[slot] != 0) {
		ev.target_kind = w->kind[slot];
		ev.have_target_kind = 1;
	}
	if ((w->mask[slot] & ECS_QTY) != 0)
		ev.amount = w->qty[slot];
	else
		ev.amount = 1;
	ev.have_amount = 1;
	snprintf(ev.source, sizeof ev.source, "gm");
	ev.have_source = 1;
	put_detail(&ev, "destroy");
	stamp_event(&ev, w);
	emit_log(&ev);
}

/* Birth keeps the new mind, the new body, and no target. Death names
 * the killer's mind and body. The victim is the target, the removed
 * mind is target_actor_id, and the corpse designation is target_kind.
 * The game master is source.
 */
static void note_life(struct ecs_world *w, uint16_t event_kind, uint64_t actor, uint64_t entity,
		      uint32_t caste, uint32_t body_kind, int32_t x, int32_t y, int have_amount,
		      int32_t amount, const char *detail, uint64_t target, uint64_t target_actor,
		      uint32_t target_kind)
{
	struct sim_event ev;

	bump_world(w);
	memset(&ev, 0, sizeof ev);
	ev.kind = event_kind;
	if (actor != 0) {
		ev.actor_id = actor;
		ev.have_actor = 1;
	}
	ev.entity_id = entity;
	ev.have_entity = 1;
	if (caste != 0) {
		ev.caste_id = caste;
		ev.have_caste = 1;
	}
	if (body_kind != 0) {
		ev.entity_kind = body_kind;
		ev.have_entity_kind = 1;
	}
	if (target != 0) {
		ev.target_id = target;
		ev.have_target = 1;
		if (target_kind != 0) {
			ev.target_kind = target_kind;
			ev.have_target_kind = 1;
		}
		if (target_actor != 0) {
			ev.target_actor_id = target_actor;
			ev.have_target_actor = 1;
		}
	}
	ev.x = x;
	ev.y = y;
	ev.have_xy = 1;
	if (have_amount) {
		ev.amount = amount;
		ev.have_amount = 1;
	}
	snprintf(ev.source, sizeof ev.source, "gm");
	ev.have_source = 1;
	put_detail(&ev, detail);
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void note_released(struct ecs_world *w, uint64_t actor)
{
	struct sim_event ev;

	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_ENTITY_RELEASED;
	ev.actor_id = actor;
	ev.have_actor = actor != 0;
	ev.entity_id = PROTO_PLAYER_OBJECT_BASE + actor;
	ev.have_entity = 1;
	put_entity_kind(w, &ev, ev.entity_id);
	put_detail(&ev, "release");
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void note_position(struct ecs_world *w, uint64_t actor, uint64_t entity, int had,
			  int32_t ox, int32_t oy, int32_t nx, int32_t ny)
{
	struct sim_event ev;
	int n;

	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_POSITION_SETTLED;
	if (actor != 0) {
		ev.actor_id = actor;
		ev.have_actor = 1;
	}
	ev.entity_id = entity;
	ev.have_entity = 1;
	if (had) {
		n = snprintf(ev.old_value, sizeof ev.old_value, "%d,%d", (int)ox, (int)oy);
		if (n > 0 && (size_t)n < sizeof ev.old_value)
			ev.have_old = 1;
	}
	n = snprintf(ev.new_value, sizeof ev.new_value, "%d,%d", (int)nx, (int)ny);
	if (n > 0 && (size_t)n < sizeof ev.new_value)
		ev.have_new = 1;
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void note_inventory(struct ecs_world *w, uint64_t actor, uint64_t entity, uint64_t target,
			   int32_t old_qty, int32_t new_qty, const char *why)
{
	struct sim_event ev;
	int n;

	/* Deer stock, hall stock, and an item leaving or entering the
	 * shared object list. The agent's private pack is not this bump.
	 */
	bump_world(w);
	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_INVENTORY_CHANGE;
	if (actor != 0) {
		ev.actor_id = actor;
		ev.have_actor = 1;
	}
	ev.entity_id = entity;
	ev.have_entity = 1;
	if (target != 0) {
		ev.target_id = target;
		ev.have_target = 1;
		put_target_kind(w, &ev, target);
	}
	n = snprintf(ev.old_value, sizeof ev.old_value, "%d", (int)old_qty);
	if (n > 0 && (size_t)n < sizeof ev.old_value)
		ev.have_old = 1;
	n = snprintf(ev.new_value, sizeof ev.new_value, "%d", (int)new_qty);
	if (n > 0 && (size_t)n < sizeof ev.new_value)
		ev.have_new = 1;
	if (why != NULL && strcmp(why, "pickup") == 0) {
		ev.action_id = (uint16_t)PROTO_ACTION_PICKUP;
		ev.have_action = 1;
	} else if (why != NULL && strcmp(why, "drop") == 0) {
		ev.action_id = (uint16_t)PROTO_ACTION_DROP;
		ev.have_action = 1;
	}
	put_detail(&ev, why);
	stamp_event(&ev, w);
	emit_log(&ev);
}

/* One economy row. entity_id is the body the resource leaves.
 * target_id is the body that receives it. entity_kind is the source
 * body's designation. resource_kind is the flowed designation. The
 * fact leaves action_id unset. have_qty writes the corpse pile.
 * Deposit and withdraw pass it clear. The meat's entity_created row
 * stays a separate existence fact and is not this score.
 */
static void note_flow(struct ecs_world *w, uint64_t actor, uint64_t source_body,
		      uint64_t dest_body, uint32_t resource, int32_t amount, int have_qty,
		      int32_t old_qty, int32_t new_qty, const char *why)
{
	struct sim_event ev;
	int n;

	bump_world(w);
	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_INVENTORY_CHANGE;
	if (actor != 0) {
		ev.actor_id = actor;
		ev.have_actor = 1;
	}
	ev.entity_id = source_body;
	ev.have_entity = source_body != 0;
	put_entity_kind(w, &ev, source_body);
	if (dest_body != 0) {
		ev.target_id = dest_body;
		ev.have_target = 1;
		put_target_kind(w, &ev, dest_body);
	}
	if (resource != 0) {
		ev.resource_kind = resource;
		ev.have_resource_kind = 1;
	}
	ev.amount = amount;
	ev.have_amount = 1;
	if (have_qty) {
		n = snprintf(ev.old_value, sizeof ev.old_value, "%d", (int)old_qty);
		if (n > 0 && (size_t)n < sizeof ev.old_value)
			ev.have_old = 1;
		n = snprintf(ev.new_value, sizeof ev.new_value, "%d", (int)new_qty);
		if (n > 0 && (size_t)n < sizeof ev.new_value)
			ev.have_new = 1;
	}
	put_writer(w, &ev, actor);
	snprintf(ev.source, sizeof ev.source, "agent");
	ev.have_source = 1;
	put_detail(&ev, why);
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void note_vitals(struct ecs_world *w, uint64_t actor, uint32_t slot)
{
	struct sim_event ev;
	int n;

	bump_agent(w, slot);
	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_VITALS_CHANGE;
	if (actor != 0) {
		ev.actor_id = actor;
		ev.have_actor = 1;
	}
	ev.entity_id = w->id[slot];
	ev.have_entity = 1;
	ev.target_id = ev.entity_id;
	ev.have_target = 1;
	put_target_kind(w, &ev, ev.entity_id);
	n = snprintf(ev.new_value, sizeof ev.new_value, "%u,%u,%u", (unsigned)w->health[slot],
		     (unsigned)w->thirst[slot], (unsigned)w->hunger[slot]);
	if (n > 0 && (size_t)n < sizeof ev.new_value)
		ev.have_new = 1;
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void note_rebuilt(uint64_t tick, uint64_t generation, uint64_t world_version)
{
	struct sim_event ev;

	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_AFFORDANCE_REBUILT;
	ev.sim_tick = tick;
	ev.generation = generation;
	ev.world_version = world_version;
	emit_log(&ev);
}

/* One row per caste and designation seen. The watcher is the
 * primary body. The body in view is the target, and target_kind is
 * the designation. A painted hall or carcass does not write one by
 * itself. Lost on process start. A full table stops new pairs
 * rather than repeating.
 */
static void contact_clear(void)
{
	contact_n = 0;
}

static int contact_new(uint32_t caste, uint32_t kind)
{
	uint32_t i;

	if (caste == 0 || kind == 0)
		return 0;
	for (i = 0; i < contact_n; i++) {
		if (contact_seen[i].caste == caste && contact_seen[i].kind == kind)
			return 0;
	}
	if (contact_n >= CONTACT_CAP)
		return 0;
	contact_seen[contact_n].caste = caste;
	contact_seen[contact_n].kind = kind;
	contact_n++;
	return 1;
}

static int within_view(int32_t ax, int32_t ay, int32_t bx, int32_t by)
{
	int32_t dx = ax > bx ? ax - bx : bx - ax;
	int32_t dy = ay > by ? ay - by : by - ay;

	return dx <= (int32_t)PROTO_VIEW6_CENTER && dy <= (int32_t)PROTO_VIEW6_CENTER;
}

/* The watcher is the primary body. The body in view is the target.
 * target_kind is the designation seen. The remembered pair is
 * (caste, that designation).
 */
static void note_contact(struct ecs_world *w, uint32_t observer, uint32_t other)
{
	struct sim_event ev;
	uint32_t seen;

	if ((w->mask[other] & ECS_KIND) == 0)
		return;
	seen = w->kind[other];
	if (!contact_new(w->caste_id[observer], seen))
		return;
	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_FIRST_CONTACT;
	ev.actor_id = w->ident_actor[observer];
	ev.have_actor = ev.actor_id != 0;
	ev.entity_id = w->id[observer];
	ev.have_entity = 1;
	ev.caste_id = w->caste_id[observer];
	ev.have_caste = 1;
	if ((w->mask[observer] & ECS_KIND) != 0 && w->kind[observer] != 0) {
		ev.entity_kind = w->kind[observer];
		ev.have_entity_kind = 1;
	}
	ev.x = w->x[observer];
	ev.y = w->y[observer];
	ev.have_xy = 1;
	ev.target_id = w->id[other];
	ev.have_target = ev.target_id != 0;
	ev.target_kind = seen;
	ev.have_target_kind = seen != 0;
	if ((w->mask[other] & ECS_IDENTITY) != 0 && w->ident_actor[other] != 0) {
		ev.target_actor_id = w->ident_actor[other];
		ev.have_target_actor = 1;
	}
	snprintf(ev.source, sizeof ev.source, "world");
	ev.have_source = 1;
	put_detail(&ev, "contact");
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void note_contacts(struct ecs_world *w)
{
	uint32_t i;

	for (i = 0; i < w->n; i++) {
		uint32_t who = w->dense[i];
		uint32_t k;

		if (!unit_body(w, who))
			continue;
		for (k = 0; k < w->n; k++) {
			uint32_t other = w->dense[k];
			uint32_t kind;

			if ((w->mask[other] & (ECS_POS | ECS_KIND)) != (ECS_POS | ECS_KIND))
				continue;
			kind = w->kind[other];
			if (kind == 0)
				continue;
			if (!within_view(w->x[who], w->y[who], w->x[other], w->y[other]))
				continue;
			note_contact(w, who, other);
		}
	}
}

static const char *result_token(uint16_t code)
{
	if (code == (uint16_t)PROTO_RESULT_REJECTED)
		return "rejected";
	if (code == (uint16_t)PROTO_RESULT_NO_TARGET)
		return "no_target";
	if (code == (uint16_t)PROTO_RESULT_EMPTY)
		return "empty";
	if (code == (uint16_t)PROTO_RESULT_FULL)
		return "full";
	if (code == (uint16_t)PROTO_RESULT_NO_ACTOR)
		return "no_actor";
	if (code == (uint16_t)PROTO_RESULT_OUT_OF_RANGE)
		return "out_of_range";
	if (code == (uint16_t)PROTO_RESULT_NOT_AFFORDED)
		return "not_afforded";
	if (code == (uint16_t)PROTO_RESULT_RELEASED)
		return "released";
	return "rejected";
}

static void note_command(struct ecs_world *w, const struct proto_action *slot, uint16_t code)
{
	struct sim_event ev;

	memset(&ev, 0, sizeof ev);
	ev.kind = code == (uint16_t)PROTO_RESULT_OK ? (uint16_t)SIM_EVENT_COMMAND_ACCEPTED
						    : (uint16_t)SIM_EVENT_COMMAND_REJECTED;
	if (slot->actor_id != 0) {
		ev.actor_id = slot->actor_id;
		ev.have_actor = 1;
	}
	ev.action_id = slot->action_id;
	ev.have_action = 1;
	/* A move, a create, a birth, and a terrain edit carry a wire
	 * value that is not a body. Trace mode keeps 0, 1, or 2.
	 * Harvest, deposit, pickup, drop, withdraw, trace target, and
	 * an account id stay on the row.
	 */
	if (slot->action_id == (uint16_t)PROTO_ACTION_TRACE_MODE) {
		ev.target_id = slot->target_id;
		ev.have_target = 1;
	} else if (slot->action_id != (uint16_t)PROTO_ACTION_W &&
		   slot->action_id != (uint16_t)PROTO_ACTION_A &&
		   slot->action_id != (uint16_t)PROTO_ACTION_S &&
		   slot->action_id != (uint16_t)PROTO_ACTION_D &&
		   slot->action_id != (uint16_t)PROTO_ACTION_CREATE &&
		   slot->action_id != (uint16_t)PROTO_ACTION_SPAWNUNIT &&
		   slot->action_id != (uint16_t)PROTO_ACTION_MODIFY_TERRAIN &&
		   slot->target_id != 0) {
		ev.target_id = slot->target_id;
		ev.have_target = 1;
	}
	if (code != (uint16_t)PROTO_RESULT_OK)
		put_detail(&ev, result_token(code));
	stamp_event(&ev, w);
	emit_log(&ev);
}

/* Drops the live account and both agent components. The body
 * stays where it is. Nothing in a tick calls this. The test is
 * the only caller until the C-layer uses the hook.
 */
static void __attribute__((unused))
release_actor(struct ecs_world *w, uint64_t actor_id)
{
	uint32_t slot;
	struct proto_action note;

	slot = ecs_find_account(w, actor_id);
	if (slot == ECS_NONE || (w->mask[slot] & ECS_PLAYER) == 0)
		return;
	ecs_ref_del(w->accts, ECS_ACCT_CAP, w->account[slot]);
	w->account[slot] = 0;
	w->gm[slot] = 0;
	w->mask[slot] &= ~(ECS_PLAYER | ECS_VITALS | ECS_IDENTITY);
	w->health[slot] = 0;
	w->thirst[slot] = 0;
	w->hunger[slot] = 0;
	w->ident_kind[slot] = 0;
	w->ident_singleton[slot] = 0;
	w->caste_len[slot] = 0;
	w->family_id[slot] = 0;
	w->caste_id[slot] = 0;
	w->owner_account[slot] = 0;
	w->ident_actor[slot] = 0;
	memset(w->caste[slot], 0, 32);
	memset(&note, 0, sizeof note);
	note.actor_id = actor_id;
	note_released(w, actor_id);
	push_result(w, &note, (uint16_t)PROTO_RESULT_RELEASED, 0);
}

static void push_result(struct ecs_world *w, const struct proto_action *slot,
			uint16_t code, uint32_t detail)
{
	struct proto_map6_result *row;

	/* The next command on this leaf publishes before communication
	 * may copy this image. Drop the oldest instead of the newest,
	 * and do not clear the prefix at tick close.
	 */
	if (w->result_n >= PROTO_MAP6_RESULT_KEEP) {
		memmove(w->results, w->results + 1,
			(size_t)(PROTO_MAP6_RESULT_KEEP - 1u) * sizeof w->results[0]);
		w->result_n = PROTO_MAP6_RESULT_KEEP - 1u;
	}
	if (w->result_n >= PROTO_MAP6_RESULT_CAP)
		return;
	row = &w->results[w->result_n++];
	memset(row, 0, sizeof *row);
	row->seq = slot->seq;
	row->actor_id = slot->actor_id;
	row->target_id = slot->target_id;
	row->action_id = slot->action_id;
	row->result_code = code;
	row->detail = detail;
	row->token_len = slot->token_len;
	if (slot->token_len > 0 && slot->token_len <= PROTO_RESUME_TOKEN_MAX)
		memcpy(row->resume_token, slot->resume_token, slot->token_len);
	row->world_version = w->world_version;
	{
		uint32_t who = actor_body(w, slot->actor_id);

		if (who != ECS_NONE)
			row->agent_version = w->agent_version[who];
		else if (slot->actor_id != 0 && slot->actor_id == w->cross_actor)
			row->agent_version = w->cross_version;
	}
}

static void finish_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			  const struct proto_action *slot, uint16_t code, uint32_t detail)
{
	push_result(w, slot, code, detail);
	project(w, chunk);
	note_command(w, slot, code);
}

/* Result target_id names the affected account. The command's
 * target_id stays 0. Communication closes that socket.
 */
static void finish_account(struct ecs_world *w, struct proto_map6_chunk *chunk,
			   const struct proto_action *slot, uint64_t account, uint16_t code)
{
	struct proto_action done;

	done = *slot;
	done.target_id = account;
	finish_action(w, chunk, &done, code, 0);
}

static uint32_t player_slot(const struct ecs_world *w, uint64_t actor)
{
	uint32_t slot;

	if (actor == 0 || actor >= PROTO_PLAYER_OBJECT_BASE)
		return ECS_NONE;
	slot = ecs_find_account(w, actor);
	if (slot == ECS_NONE || (w->mask[slot] & ECS_PLAYER) == 0)
		return ECS_NONE;
	return slot;
}

/* A player login, or a caste unit admitted by its unit actor id.
 * Unit ids sit at and above PROTO_UNIT_ACTOR_BASE, so player_slot
 * has already refused them.
 */
static uint32_t actor_body(const struct ecs_world *w, uint64_t actor)
{
	uint32_t slot;
	uint32_t i;

	slot = player_slot(w, actor);
	if (slot != ECS_NONE)
		return slot;
	if (actor < PROTO_UNIT_ACTOR_BASE)
		return ECS_NONE;
	for (i = 0; i < w->n; i++) {
		uint32_t s = w->dense[i];

		if (!unit_body(w, s))
			continue;
		if (w->ident_actor[s] == actor)
			return s;
	}
	return ECS_NONE;
}

static int tick_close(const struct proto_action *slot)
{
	return slot->action_id == 0 && slot->actor_id == 0 && slot->seq == 0 &&
	       slot->target_id == 0;
}

static void step_dest(uint16_t action, int32_t *x, int32_t *y)
{
	if (action == PROTO_ACTION_W)
		(*y)++;
	else if (action == PROTO_ACTION_A)
		(*x)--;
	else if (action == PROTO_ACTION_S)
		(*y)--;
	else
		(*x)++;
}

static void move_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			const struct proto_action *slot)
{
	uint32_t slot_i;
	int32_t ox;
	int32_t oy;
	int32_t nx;
	int32_t ny;
	uint16_t code;
	uint32_t detail;

	slot_i = actor_body(w, slot->actor_id);
	if (slot_i == ECS_NONE || (w->mask[slot_i] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	ox = w->x[slot_i];
	oy = w->y[slot_i];
	nx = ox;
	ny = oy;
	step_dest(slot->action_id, &nx, &ny);
	if (!afford_listed(slot->actor_id, slot->action_id, 0, nx, ny)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	if (!cell_enterable(w, slot_i, nx, ny, &code, &detail)) {
		finish_action(w, chunk, slot, code, detail);
		return;
	}
	place(w, slot_i, nx, ny);
	store_touch();
	bump_agent(w, slot_i);
	note_position(w, slot->actor_id, w->id[slot_i], 1, ox, oy, nx, ny);
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static void harvest_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			   const struct proto_action *slot)
{
	uint32_t who;
	uint32_t deer;
	uint16_t code;
	uint64_t item_id;
	uint32_t item;
	int32_t old_qty;

	who = actor_body(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	deer = ecs_find(w, slot->target_id);
	if (!harvest_ok(w, who, deer, &code)) {
		finish_action(w, chunk, slot, code, 0);
		return;
	}
	item_id = take_id();
	if (item_id == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	old_qty = w->qty[deer];
	w->qty[deer]--;
	item = ecs_spawn(w, item_id);
	if (item == ECS_NONE) {
		w->qty[deer]++;
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	ecs_set_kind(w, item, RULESET6_KIND_MEAT);
	ecs_set_name(w, item, "meat", 4);
	ecs_set_qty(w, item, 1);
	ecs_clear_pos(w, item);
	if (ecs_inv_add(w, who, item_id) != 0) {
		destroy_slot(w, item);
		w->qty[deer]++;
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	store_touch();
	afford_touch();
	bump_agent(w, who);
	note_created(w, slot->actor_id, item_id, w->id[who], "harvest");
	note_flow(w, slot->actor_id, w->id[deer], w->id[who], RULESET6_KIND_MEAT, 1, 1, old_qty,
		  w->qty[deer], "harvest");
	if (w->qty[deer] == 0)
		destroy_tree(w, deer, slot->actor_id, "harvest", NULL, NULL);
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static void deposit_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			   const struct proto_action *slot)
{
	uint32_t who;
	uint32_t hall;
	uint32_t item;
	uint32_t saved;
	uint16_t code;
	uint64_t item_id;

	who = actor_body(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	item_id = slot->target_id;
	if (!deposit_ok(w, who, item_id, &code)) {
		finish_action(w, chunk, slot, code, 0);
		return;
	}
	if (!hall_in_range(w, who, &hall) || inv_index(w, who, item_id, &saved) != 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	item = ecs_find(w, item_id);
	if (ecs_inv_remove(w, who, item_id) != 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	if (ecs_inv_add(w, hall, item_id) != 0) {
		ecs_inv_insert(w, who, saved, item_id);
		if (inv_has(w, who, item_id))
			finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		else
			finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_REJECTED, 0);
		return;
	}
	store_touch();
	afford_touch();
	bump_agent(w, who);
	note_flow(w, slot->actor_id, w->id[who], w->id[hall],
		  (w->mask[item] & ECS_KIND) ? w->kind[item] : 0, 1, 0, 0, 0, "deposit");
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static void withdraw_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			    const struct proto_action *slot)
{
	uint32_t who;
	uint32_t holder;
	uint32_t item;
	uint32_t saved;
	uint16_t code;
	uint64_t item_id;

	who = actor_body(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	item_id = slot->target_id;
	if (!withdraw_ok(w, who, item_id, &code)) {
		finish_action(w, chunk, slot, code, 0);
		return;
	}
	holder = holder_of(w, item_id);
	if (holder == ECS_NONE || inv_index(w, holder, item_id, &saved) != 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	item = ecs_find(w, item_id);
	if (ecs_inv_remove(w, holder, item_id) != 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	if (ecs_inv_add(w, who, item_id) != 0) {
		ecs_inv_insert(w, holder, saved, item_id);
		if (inv_has(w, holder, item_id))
			finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		else
			finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_REJECTED, 0);
		return;
	}
	store_touch();
	afford_touch();
	bump_agent(w, who);
	note_flow(w, slot->actor_id, w->id[holder], w->id[who],
		  (item != ECS_NONE && (w->mask[item] & ECS_KIND)) ? w->kind[item] : 0, 1, 0, 0, 0,
		  "withdraw");
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

/* A player body, designation 30, placed by the store and not yet
 * claimed by a login. The identity actor is the wire account. The
 * cell and the object id stay when ENTER binds it.
 */
static uint32_t planted_body(const struct ecs_world *w, uint64_t actor_id)
{
	uint32_t i;

	if (actor_id == 0)
		return ECS_NONE;
	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];

		if ((w->mask[slot] & (ECS_POS | ECS_KIND | ECS_IDENTITY)) !=
		    (ECS_POS | ECS_KIND | ECS_IDENTITY))
			continue;
		if (w->kind[slot] != RULESET6_KIND_PLAYER)
			continue;
		if (w->ident_actor[slot] != actor_id)
			continue;
		if (w->mask[slot] & ECS_PLAYER)
			continue;
		return slot;
	}
	return ECS_NONE;
}

static uint32_t positioned_players(const struct ecs_world *w)
{
	uint32_t i;
	uint32_t n = 0;

	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];

		if ((w->mask[slot] & (ECS_PLAYER | ECS_POS)) == (ECS_PLAYER | ECS_POS))
			n++;
	}
	return n;
}

/* caste 0 counts every living unit. Any other value counts that caste. */
static uint32_t living_units(const struct ecs_world *w, uint32_t caste)
{
	uint32_t i;
	uint32_t n = 0;

	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];

		if (!unit_body(w, slot))
			continue;
		if (caste != 0 && w->caste_id[slot] != caste)
			continue;
		n++;
	}
	return n;
}

static int take_i32(const char *s, uint16_t n, uint16_t *used, int32_t *out)
{
	uint16_t i = 0;
	int neg = 0;
	uint32_t v = 0;

	if (n == 0)
		return -1;
	if (s[0] == '-') {
		neg = 1;
		i = 1;
		if (i >= n)
			return -1;
	}
	if (s[i] < '0' || s[i] > '9')
		return -1;
	while (i < n && s[i] >= '0' && s[i] <= '9') {
		uint32_t d = (uint32_t)(s[i] - '0');

		if (v > 214748364u || (v == 214748364u && d > (neg ? 8u : 7u)))
			return -1;
		v = v * 10u + d;
		i++;
	}
	if (neg && v == 2147483648u)
		*out = (int32_t)(-2147483647 - 1);
	else if (neg)
		*out = -(int32_t)v;
	else
		*out = (int32_t)v;
	*used = i;
	return 0;
}

/* Exact "x:<int> y:<int>". One space. Optional minus. No trailing junk. */
static int parse_spawn(const char *s, uint16_t len, int32_t *x, int32_t *y)
{
	uint16_t used;
	uint16_t i;

	if (s == NULL || len < 7 || len > 56)
		return -1;
	if (s[0] != 'x' || s[1] != ':')
		return -1;
	if (take_i32(s + 2, (uint16_t)(len - 2u), &used, x) != 0)
		return -1;
	i = (uint16_t)(2u + used);
	if ((uint32_t)i + 3u > len || s[i] != ' ' || s[i + 1] != 'y' || s[i + 2] != ':')
		return -1;
	i = (uint16_t)(i + 3u);
	if (take_i32(s + i, (uint16_t)(len - i), &used, y) != 0)
		return -1;
	if ((uint16_t)(i + used) != len)
		return -1;
	return 0;
}

static int spawn_cell(const struct ecs_world *w, const struct proto_enter *enter, int set,
		      int32_t *x, int32_t *y)
{
	int32_t sx;
	int32_t sy;
	uint16_t code;
	uint32_t detail;

	if (!set || enter->spawn_len == 0 || enter->spawn_len > 56)
		return first_walkable(w, x, y);
	if (parse_spawn(enter->spawn, enter->spawn_len, &sx, &sy) != 0)
		return first_walkable(w, x, y);
	if (!cell_enterable(w, ECS_NONE, sx, sy, &code, &detail))
		return first_walkable(w, x, y);
	*x = sx;
	*y = sy;
	return 1;
}

static void plant_agent(struct ecs_world *w, uint32_t slot, uint64_t actor,
			const struct proto_enter *enter, int set)
{
	uint16_t kind = (uint16_t)PROTO_IDENTITY_PLAYER;
	uint16_t caste_len = 0;

	w->health[slot] = 100;
	w->thirst[slot] = 0;
	w->hunger[slot] = 0;
	w->ident_actor[slot] = actor;
	w->family_id[slot] = 0;
	w->ident_singleton[slot] = 0;
	w->caste_len[slot] = 0;
	memset(w->caste[slot], 0, 32);
	if (set) {
		if (enter->identity_kind == PROTO_IDENTITY_PLAYER ||
		    enter->identity_kind == PROTO_IDENTITY_AGENT)
			kind = enter->identity_kind;
		if (enter->actor_id != 0)
			w->ident_actor[slot] = enter->actor_id;
		w->family_id[slot] = 0;
		w->ident_singleton[slot] = enter->singleton;
		if (enter->caste_len <= 32)
			caste_len = enter->caste_len;
		w->caste_len[slot] = caste_len;
		if (caste_len != 0)
			memcpy(w->caste[slot], enter->caste, caste_len);
	}
	w->ident_kind[slot] = (uint8_t)kind;
	w->mask[slot] |= ECS_VITALS | ECS_IDENTITY;
}

static void enter_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			 const struct proto_action *slot)
{
	uint64_t id;
	uint32_t slot_i;
	int32_t x;
	int32_t y;
	struct proto_enter entered;
	int entered_set;

	take_enter(&entered, &entered_set);
	if (player_slot(w, slot->actor_id) != ECS_NONE) {
		uint32_t who = player_slot(w, slot->actor_id);

		w->gm[who] = entered_set &&
			entered.reserved0 == (uint16_t)PROTO_ACCOUNT_GAME_MASTER;
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
		return;
	}
	{
		uint32_t who = planted_body(w, slot->actor_id);

		if (who != ECS_NONE) {
			if (positioned_players(w) >= afford_actor_limit) {
				finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
				return;
			}
			if (ecs_set_player(w, who, slot->actor_id) != 0) {
				finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
				return;
			}
			/* The planted body has no inventory component.
			 * The creator test requires that absence. Claim
			 * adds an empty pack.
			 */
			if ((w->mask[who] & ECS_INV) == 0) {
				w->mask[who] |= ECS_INV;
				w->inv_n[who] = 0;
			}
			w->gm[who] = entered_set &&
				entered.reserved0 == (uint16_t)PROTO_ACCOUNT_GAME_MASTER;
			store_touch();
			finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
			return;
		}
	}
	if (positioned_players(w) >= afford_actor_limit) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	if (slot->actor_id == 0 || slot->actor_id >= PROTO_PLAYER_OBJECT_BASE ||
	    !spawn_cell(w, &entered, entered_set, &x, &y)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	id = PROTO_PLAYER_OBJECT_BASE + slot->actor_id;
	slot_i = ecs_spawn(w, id);
	if (slot_i == ECS_NONE || ecs_set_player(w, slot_i, slot->actor_id) != 0) {
		if (slot_i != ECS_NONE)
			destroy_slot(w, slot_i);
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	place(w, slot_i, x, y);
	bump_agent(w, slot_i);
	ecs_set_kind(w, slot_i, RULESET6_KIND_PLAYER);
	ecs_set_name(w, slot_i, "player", 6);
	plant_agent(w, slot_i, slot->actor_id, &entered, entered_set);
	w->mask[slot_i] |= ECS_INV;
	w->inv_n[slot_i] = 0;
	w->gm[slot_i] = entered_set &&
		entered.reserved0 == (uint16_t)PROTO_ACCOUNT_GAME_MASTER;
	store_touch();
	note_created(w, slot->actor_id, id, 0, "enter");
	note_position(w, slot->actor_id, id, 0, 0, 0, x, y);
	note_vitals(w, slot->actor_id, slot_i);
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static void leave_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			 const struct proto_action *slot)
{
	uint32_t who;

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	/* The role arrived with this login. A kept body is not a
	 * game master until the next ENTER. Flush does not decide
	 * this. The body, the cell, the inventory, and the account
	 * stay. A later login finds this object.
	 */
	w->gm[who] = 0;
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static int near_player(const struct ecs_world *w, uint32_t who, int32_t x, int32_t y)
{
	int32_t dx;
	int32_t dy;

	if ((w->mask[who] & ECS_POS) == 0)
		return 0;
	dx = w->x[who] - x;
	dy = w->y[who] - y;
	if (dx < 0)
		dx = -dx;
	if (dy < 0)
		dy = -dy;
	return dx <= 1 && dy <= 1;
}

static void kind_word(uint32_t kind, char *dst, size_t cap)
{
	const char *word = NULL;

	if (kind == RULESET6_KIND_DEER)
		word = "deer";
	else if (kind == RULESET6_KIND_MEAT)
		word = "meat";
	else if (kind == RULESET6_KIND_HALL)
		word = "hall";
	else if (kind == RULESET6_KIND_BAG)
		word = "bag";
	else if (kind == RULESET6_KIND_PLAYER)
		word = "player";
	else if (kind == RULESET6_KIND_DEAD_PLAYER)
		word = "dead-player";
	else if (kind == RULESET6_KIND_UNIT)
		word = "unit";
	else if (kind == RULESET6_KIND_DEAD_UNIT)
		word = "dead-unit";
	else if (kind == RULESET6_KIND_DEER_LIVE)
		word = "live-deer";
	if (word != NULL)
		snprintf(dst, cap, "%s", word);
	else
		snprintf(dst, cap, "%u", kind);
}

static void scan_store(const struct proto_action *slot, const char *text, uint32_t n)
{
	memset(&scan_note, 0, sizeof scan_note);
	scan_note.seq = slot->seq;
	if (n > PROTO_SCAN_MAX)
		n = PROTO_SCAN_MAX;
	scan_note.nbytes = n;
	if (n != 0 && text != NULL)
		memcpy(scan_note.bytes, text, n);
}

struct scan_w {
	char b[PROTO_SCAN_MAX];
	uint32_t n;
	int dropped;
};

static void scan_line(struct scan_w *buf, const char *line)
{
	size_t len;

	if (buf->dropped || line == NULL)
		return;
	len = strlen(line);
	if ((size_t)buf->n + len + 1u > PROTO_SCAN_MAX) {
		buf->dropped = 1;
		return;
	}
	memcpy(buf->b + buf->n, line, len);
	buf->n += (uint32_t)len;
	buf->b[buf->n++] = '\n';
}

static void scan_finish(struct scan_w *buf, const struct proto_action *slot)
{
	if (buf->dropped && (size_t)buf->n + 10u <= PROTO_SCAN_MAX) {
		memcpy(buf->b + buf->n, "truncated\n", 10);
		buf->n += 10u;
	}
	scan_store(slot, buf->b, buf->n);
}

static void scan_identity(const struct ecs_world *w, uint32_t slot, char *dst, size_t cap)
{
	uint32_t kind = (w->mask[slot] & ECS_KIND) ? w->kind[slot] : 0;
	char word[16];

	kind_word(kind, word, sizeof word);
	if (kind == RULESET6_KIND_UNIT)
		snprintf(dst, cap, "unit %llu actor %llu caste %u owner %llu",
			 (unsigned long long)w->id[slot],
			 (unsigned long long)w->ident_actor[slot], w->caste_id[slot],
			 (unsigned long long)w->owner_account[slot]);
	else if (kind == RULESET6_KIND_PLAYER)
		snprintf(dst, cap, "player %llu account %llu",
			 (unsigned long long)w->id[slot],
			 (unsigned long long)w->account[slot]);
	else
		snprintf(dst, cap, "%s %llu", word, (unsigned long long)w->id[slot]);
}

static void scan_props(const struct ecs_world *w, uint32_t slot, char *dst, size_t cap)
{
	uint32_t kind = (w->mask[slot] & ECS_KIND) ? w->kind[slot] : 0;
	int n;

	n = snprintf(dst, cap, "at %d,%d kind %u", (int)w->x[slot], (int)w->y[slot], kind);
	if (n < 0 || (size_t)n >= cap)
		return;
	if (w->mask[slot] & ECS_VITALS) {
		n += snprintf(dst + n, cap - (size_t)n, " health %u thirst %u hunger %u",
			      w->health[slot], w->thirst[slot], w->hunger[slot]);
		if (n < 0 || (size_t)n >= cap)
			return;
	}
	if (w->mask[slot] & ECS_QTY) {
		n += snprintf(dst + n, cap - (size_t)n, " qty %d", (int)w->qty[slot]);
		if (n < 0 || (size_t)n >= cap)
			return;
	}
	if (w->mask[slot] & ECS_CAP)
		snprintf(dst + n, cap - (size_t)n, " cap %d", (int)w->capv[slot]);
}

static void scan_item(const struct ecs_world *w, uint64_t id, char *dst, size_t cap)
{
	uint32_t item = ecs_find(w, id);
	char name[PROTO_MAP6_NAME_MAX + 1u];
	char word[16];
	uint16_t len;

	if (item == ECS_NONE) {
		snprintf(dst, cap, "%llu", (unsigned long long)id);
		return;
	}
	if ((w->mask[item] & ECS_NAME) != 0 && w->name_len[item] > 0) {
		len = w->name_len[item];
		if (len > PROTO_MAP6_NAME_MAX)
			len = (uint16_t)PROTO_MAP6_NAME_MAX;
		memcpy(name, w->name[item], len);
		name[len] = '\0';
	} else {
		uint32_t kind = (w->mask[item] & ECS_KIND) ? w->kind[item] : 0;

		kind_word(kind, word, sizeof word);
		snprintf(name, sizeof name, "%s", word);
	}
	if (w->mask[item] & ECS_QTY)
		snprintf(dst, cap, "%s %llu qty %d", name, (unsigned long long)id,
			 (int)w->qty[item]);
	else
		snprintf(dst, cap, "%s %llu", name, (unsigned long long)id);
}

static void scan_pack(const struct ecs_world *w, uint32_t slot, struct scan_w *buf)
{
	char line[192];
	uint32_t n;
	uint32_t i;

	if (w->mask[slot] & ECS_INV) {
		n = w->inv_n[slot];
		if (n > ECS_INV_CAP)
			n = ECS_INV_CAP;
		snprintf(line, sizeof line, "pack %u/%u", n, ECS_INV_CAP);
		scan_line(buf, line);
		for (i = 0; i < n; i++) {
			scan_item(w, w->inv[slot][i], line, sizeof line);
			scan_line(buf, line);
		}
	} else {
		scan_line(buf, "pack 0");
	}
}

static const char *terrain_word(uint32_t id)
{
	if (id == PROTO_TERRAIN_WATER)
		return "water";
	if (id == PROTO_TERRAIN_COAST)
		return "coast";
	if (id == PROTO_TERRAIN_PLAINS)
		return "plains";
	if (id == PROTO_TERRAIN_FOREST)
		return "forest";
	if (id == PROTO_TERRAIN_MOUNTAIN)
		return "mountain";
	return NULL;
}

/* The second scan line. Off the map is "off map". A known terrain
 * id is "terrain N word". Any other id is "terrain N".
 */
static void scan_cell_line(const struct ecs_world *w, int32_t x, int32_t y, char *dst,
			   size_t cap)
{
	uint32_t terrain = 0;
	const char *word;

	if (!terrain_at(w, x, y, &terrain)) {
		snprintf(dst, cap, "off map");
		return;
	}
	word = terrain_word(terrain);
	if (word != NULL)
		snprintf(dst, cap, "terrain %u %s", terrain, word);
	else
		snprintf(dst, cap, "terrain %u", terrain);
}

/* Game master. The cell is x, y. The first line names the cell.
 * The second line is the terrain, or off map. An empty cell has
 * no occupant lines. The text is ruleset6_take_scan. This does
 * not change a column.
 */
static void scan_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			const struct proto_action *slot)
{
	uint32_t who;
	uint32_t occ[ECS_MAX];
	uint32_t n;
	uint32_t i;
	struct scan_w buf;
	char line[192];

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		scan_store(slot, NULL, 0);
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	if (!actor_gm(w, who)) {
		scan_store(slot, NULL, 0);
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	memset(&buf, 0, sizeof buf);
	n = ecs_at(w, slot->x, slot->y, occ, ECS_MAX);
	if (n == 0)
		snprintf(line, sizeof line, "scan %d %d empty", (int)slot->x, (int)slot->y);
	else
		snprintf(line, sizeof line, "scan %d %d", (int)slot->x, (int)slot->y);
	scan_line(&buf, line);
	scan_cell_line(w, slot->x, slot->y, line, sizeof line);
	scan_line(&buf, line);
	if (n == 0) {
		scan_finish(&buf, slot);
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
		return;
	}
	for (i = 0; i < n; i++) {
		scan_identity(w, occ[i], line, sizeof line);
		scan_line(&buf, line);
	}
	for (i = 0; i < n; i++) {
		scan_props(w, occ[i], line, sizeof line);
		scan_line(&buf, line);
		scan_pack(w, occ[i], &buf);
	}
	scan_finish(&buf, slot);
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static void kick_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			const struct proto_action *slot)
{
	uint32_t who;
	uint32_t occ[4];
	uint32_t n;
	uint32_t i;
	uint32_t found = ECS_NONE;

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	if (!actor_gm(w, who)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	n = ecs_at(w, slot->x, slot->y, occ, 4);
	for (i = 0; i < n; i++) {
		if ((w->mask[occ[i]] & ECS_PLAYER) == 0)
			continue;
		if (found != ECS_NONE) {
			finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0);
			return;
		}
		found = occ[i];
	}
	if (found == ECS_NONE) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0);
		return;
	}
	finish_account(w, chunk, slot, w->account[found], (uint16_t)PROTO_RESULT_OK);
}

static void destroy_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			   const struct proto_action *slot)
{
	uint32_t who;
	uint32_t occ[4];
	uint32_t n;
	uint32_t body;
	uint32_t kicks;

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	if (!actor_gm(w, who)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	n = ecs_at(w, slot->x, slot->y, occ, 4);
	if (n == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0);
		return;
	}
	if (n != 1) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	body = occ[0];
	/* A unit keeps its caste row and its socket. Only a player
	 * login is closed, including one carried in the pack. The
	 * tree writes those rows. Zero logins still need one OK.
	 */
	kicks = destroy_tree(w, body, slot->actor_id, "destroy", chunk, slot);
	store_touch();
	if (kicks == 0)
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
	else
		project(w, chunk);
}

/* Last two resume-token bytes, little-endian. Length 2 is only
 * the designation. A longer token keeps a client prefix in front.
 */
static int token_designation(const struct proto_action *slot, uint16_t *kind)
{
	uint16_t n;
	unsigned lo;
	unsigned hi;

	if (slot->token_len < 2 || slot->token_len > PROTO_RESUME_TOKEN_MAX)
		return 0;
	n = slot->token_len;
	lo = slot->resume_token[n - 2u];
	hi = slot->resume_token[n - 1u];
	*kind = (uint16_t)(lo | (hi << 8));
	return 1;
}

/* Game master birth. target_id is caste.id. reserved1 is the owner
 * agent account. The designation is the last two token bytes.
 * Any designation except 0 is accepted. The body stores identity
 * agent and a unit mind. Designation 30 on this path is the player
 * designation. It is not an entered player and it is not ECS_PLAYER.
 * This does not read the database and it does not write caste or
 * worker_slot.
 */
static void birth_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			 const struct proto_action *slot)
{
	uint32_t who;
	uint32_t spawned;
	uint16_t code;
	uint16_t designation = 0;
	uint32_t detail;
	uint64_t id;
	uint64_t actor;
	uint64_t owner;

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	owner = slot->reserved1;
	if (!actor_gm(w, who) || slot->target_id == 0 || slot->target_id > 2147483647ull ||
	    owner < PROTO_AGENT_ACTOR_BASE || owner >= PROTO_PLAYER_OBJECT_BASE ||
	    !token_designation(slot, &designation) || designation == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	if (!cell_enterable(w, ECS_NONE, slot->x, slot->y, &code, &detail)) {
		finish_action(w, chunk, slot, code, detail);
		return;
	}
	if (living_units(w, (uint32_t)slot->target_id) >= PROTO_ACTOR_CAP ||
	    positioned_players(w) + living_units(w, 0) >= afford_actor_limit) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	id = take_id();
	if (id == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	actor = PROTO_UNIT_ACTOR_BASE + id;
	spawned = ecs_spawn(w, id);
	if (spawned == ECS_NONE) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	place(w, spawned, slot->x, slot->y);
	ecs_set_kind(w, spawned, designation);
	w->health[spawned] = 100;
	w->thirst[spawned] = 0;
	w->hunger[spawned] = 0;
	w->ident_kind[spawned] = (uint8_t)PROTO_IDENTITY_AGENT;
	w->ident_actor[spawned] = actor;
	w->family_id[spawned] = 0;
	w->caste_id[spawned] = (uint32_t)slot->target_id;
	w->owner_account[spawned] = owner;
	w->mask[spawned] |= ECS_VITALS | ECS_IDENTITY;
	/* Harvest is offered only when this pack is published. A unit
	 * with no inventory component has no pack, so the verb never
	 * appears. An empty pack is room.
	 */
	if (designation == (uint16_t)RULESET6_KIND_UNIT) {
		w->mask[spawned] |= ECS_INV;
		w->inv_n[spawned] = 0;
	}
	store_touch();
	note_life(w, (uint16_t)SIM_EVENT_BIRTH, actor, id, (uint32_t)slot->target_id, designation,
		  slot->x, slot->y, 0, 0, "birth", 0, 0, 0);
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

/* An even kind at or above 30 is living. The corpse is the next
 * number. An odd kind is already a corpse. A hall, a bag, and meat
 * sit below 30 and are refused. Kind 50 is the only quantity pile.
 */
static int corpse_kind(uint32_t kind, uint32_t *corpse, int *deer)
{
	if (kind < 30u || (kind & 1u) != 0)
		return 0;
	*corpse = kind + 1u;
	*deer = kind == RULESET6_KIND_DEER_LIVE;
	return 1;
}

static int mind_bound(const struct ecs_world *w, uint32_t slot)
{
	if ((w->mask[slot] & (ECS_VITALS | ECS_IDENTITY)) != (ECS_VITALS | ECS_IDENTITY))
		return 0;
	return w->ident_actor[slot] != 0;
}

/* Game master. One living body on the cell. A bound mind is not
 * required. When a mind is bound, the log row names it and identity
 * and vitals are then cleared. An empty body keeps a null
 * target_actor_id and its missing identity is left alone. The
 * object id, the cell, and the pack stay. The result target stays
 * 0 so communication does not close a socket.
 */
static void death_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			 const struct proto_action *slot)
{
	uint32_t who;
	uint32_t occ[4];
	uint32_t n;
	uint32_t body;
	uint32_t kind;
	uint32_t corpse = 0;
	uint64_t dying;
	uint64_t id;
	int deer = 0;

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	if (!actor_gm(w, who)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	n = ecs_at(w, slot->x, slot->y, occ, 4);
	if (n == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0);
		return;
	}
	if (n != 1) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	body = occ[0];
	kind = (w->mask[body] & ECS_KIND) ? w->kind[body] : 0;
	if (!corpse_kind(kind, &corpse, &deer)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	id = w->id[body];
	dying = 0;
	if (mind_bound(w, body)) {
		dying = w->ident_actor[body];
		w->health[body] = 0;
	}
	note_life(w, (uint16_t)SIM_EVENT_DEATH, slot->actor_id, w->id[who], 0,
		  (w->mask[who] & ECS_KIND) ? w->kind[who] : 0, w->x[who], w->y[who], deer, 5,
		  "death", id, dying, corpse);
	if (dying != 0) {
		w->mask[body] &= ~(ECS_VITALS | ECS_IDENTITY);
		w->ident_kind[body] = 0;
		w->ident_singleton[body] = 0;
		w->ident_actor[body] = 0;
		w->caste_len[body] = 0;
		w->family_id[body] = 0;
		w->caste_id[body] = 0;
		memset(w->caste[body], 0, 32);
	}
	ecs_set_kind(w, body, corpse);
	if (deer) {
		ecs_set_qty(w, body, 5);
		ecs_set_cap(w, body, 5);
	}
	store_touch();
	afford_touch();
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static void create_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			  const struct proto_action *slot)
{
	uint32_t who;
	uint32_t kind;
	uint16_t code;
	uint32_t detail;
	uint64_t id;
	uint32_t spawned;

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	if (!actor_gm(w, who) || slot->target_id == 0 || slot->target_id > 0xffffffffull) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	if (!cell_enterable(w, ECS_NONE, slot->x, slot->y, &code, &detail)) {
		finish_action(w, chunk, slot, code, detail);
		return;
	}
	kind = (uint32_t)slot->target_id;
	id = take_id();
	if (id == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	spawned = ecs_spawn(w, id);
	if (spawned == ECS_NONE) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	place(w, spawned, slot->x, slot->y);
	ecs_set_kind(w, spawned, kind);
	if (kind == RULESET6_KIND_DEER) {
		ecs_set_name(w, spawned, "deer", 4);
		ecs_set_qty(w, spawned, 5);
		ecs_set_cap(w, spawned, 5);
	} else if (kind == RULESET6_KIND_HALL) {
		ecs_set_name(w, spawned, "hall", 4);
		ecs_set_qty(w, spawned, 0);
		ecs_set_cap(w, spawned, 100);
		w->mask[spawned] |= ECS_INV;
		w->inv_n[spawned] = 0;
	} else if (kind == RULESET6_KIND_BAG) {
		ecs_set_name(w, spawned, "bag", 3);
		ecs_set_qty(w, spawned, 0);
		ecs_set_cap(w, spawned, 100);
		w->mask[spawned] |= ECS_INV;
		w->inv_n[spawned] = 0;
	}
	store_touch();
	note_created(w, slot->actor_id, id, w->id[who], "create");
	note_position(w, slot->actor_id, id, 0, 0, 0, slot->x, slot->y);
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

/* The accepted command stays a separate row. This one is the edit:
 * the cell, the old terrain, and the new terrain. Rank keeps it.
 */
static void note_terrain(struct ecs_world *w, const struct proto_action *slot, uint32_t old_terrain,
			 uint32_t new_terrain)
{
	struct sim_event ev;
	int n;

	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_COMMAND_ACCEPTED;
	if (slot->actor_id != 0) {
		ev.actor_id = slot->actor_id;
		ev.have_actor = 1;
	}
	ev.action_id = (uint16_t)PROTO_ACTION_MODIFY_TERRAIN;
	ev.have_action = 1;
	ev.x = slot->x;
	ev.y = slot->y;
	ev.have_xy = 1;
	ev.amount = (int32_t)new_terrain;
	ev.have_amount = 1;
	n = snprintf(ev.old_value, sizeof ev.old_value, "%u", old_terrain);
	if (n > 0 && (size_t)n < sizeof ev.old_value)
		ev.have_old = 1;
	n = snprintf(ev.new_value, sizeof ev.new_value, "%u", new_terrain);
	if (n > 0 && (size_t)n < sizeof ev.new_value)
		ev.have_new = 1;
	snprintf(ev.source, sizeof ev.source, "gm");
	ev.have_source = 1;
	put_detail(&ev, "terrain");
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void terrain_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			   const struct proto_action *slot)
{
	uint32_t who;
	uint32_t terrain;

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	if (!actor_gm(w, who) ||
	    !afford_has(slot->actor_id, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN, slot->target_id)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	terrain = (uint32_t)slot->target_id;
	if (slot->x >= 0 && slot->y >= 0 && w->width != 0 &&
	    (uint32_t)slot->x < w->width && (uint32_t)slot->y < w->height) {
		uint32_t idx = (uint32_t)slot->y * w->width + (uint32_t)slot->x;
		struct proto_map6_cell *cell = &w->cells[idx];

		if (idx < w->cell_count && cell->x == slot->x && cell->y == slot->y) {
			if (cell->terrain_id != terrain) {
				uint32_t old_terrain = cell->terrain_id;

				cell->terrain_id = terrain;
				cell->watermark = w->sim_tick;
				bump_world(w);
				store_touch();
				afford_touch();
				note_terrain(w, slot, old_terrain, terrain);
			}
			finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
			return;
		}
	}
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0);
}

static void pickup_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			  const struct proto_action *slot)
{
	uint32_t who;
	uint32_t item;
	int32_t x;
	int32_t y;

	who = actor_body(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	item = ecs_find(w, slot->target_id);
	if (item == ECS_NONE || (w->mask[item] & ECS_POS) == 0 || !item_kind(w, item) ||
	    !within_one(w, who, item)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	if (w->inv_n[who] >= ECS_INV_CAP) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	x = w->x[item];
	y = w->y[item];
	ecs_clear_pos(w, item);
	if (ecs_inv_add(w, who, slot->target_id) != 0) {
		place(w, item, x, y);
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		return;
	}
	store_touch();
	afford_touch();
	bump_agent(w, who);
	note_inventory(w, slot->actor_id, slot->target_id, w->id[who], item_add(w, item),
		      item_add(w, item), "pickup");
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static void drop_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			const struct proto_action *slot)
{
	uint32_t who;
	uint32_t item;
	uint32_t terrain;
	uint32_t occ[1];

	who = actor_body(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	if (!afford_has(slot->actor_id, (uint16_t)PROTO_ACTION_DROP, slot->target_id)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	item = ecs_find(w, slot->target_id);
	if (item == ECS_NONE || !item_kind(w, item) || !inv_has(w, who, slot->target_id)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	if (!near_player(w, who, slot->x, slot->y)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OUT_OF_RANGE, 0);
		return;
	}
	if (!terrain_at(w, slot->x, slot->y, &terrain)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0);
		return;
	}
	if (ecs_at(w, slot->x, slot->y, occ, 1) != 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	if (ecs_inv_remove(w, who, slot->target_id) != 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	place(w, item, slot->x, slot->y);
	store_touch();
	bump_agent(w, who);
	note_position(w, slot->actor_id, slot->target_id, 0, 0, 0, slot->x, slot->y);
	note_inventory(w, slot->actor_id, slot->target_id, w->id[who], item_add(w, item),
		      item_add(w, item), "drop");
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static void pause_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			 const struct proto_action *slot)
{
	uint32_t who;

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	if (paused || !pause_allowed(w, who)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	paused = 1;
	tick_blocked = 1;
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static void unpause_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			   const struct proto_action *slot)
{
	uint32_t who;

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	if (!paused || !pause_allowed(w, who)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	paused = 0;
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static int trace_actor(struct ecs_world *w, struct proto_map6_chunk *chunk,
		       const struct proto_action *slot, uint32_t *who_out)
{
	uint32_t who;

	who = player_slot(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return 0;
	}
	if (!trace_config || !actor_gm(w, who)) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return 0;
	}
	*who_out = who;
	return 1;
}

static const char *trace_mode_word(uint64_t mode)
{
	if (mode == 0)
		return "off";
	if (mode == 1)
		return "on";
	return "entity";
}

static void note_trace_mode(struct ecs_world *w, const struct proto_action *slot)
{
	struct sim_event ev;

	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_TRACE_MODE;
	ev.actor_id = slot->actor_id;
	ev.have_actor = 1;
	ev.target_id = slot->target_id;
	ev.have_target = 1;
	ev.action_id = slot->action_id;
	ev.have_action = 1;
	put_detail(&ev, trace_mode_word(slot->target_id));
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void note_trace_target(struct ecs_world *w, const struct proto_action *slot)
{
	struct sim_event ev;

	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_TRACE_TARGET;
	ev.actor_id = slot->actor_id;
	ev.have_actor = 1;
	ev.target_id = slot->target_id;
	ev.have_target = 1;
	ev.entity_id = slot->target_id;
	ev.have_entity = 1;
	put_target_kind(w, &ev, slot->target_id);
	ev.action_id = slot->action_id;
	ev.have_action = 1;
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void trace_mode_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
			      const struct proto_action *slot)
{
	uint32_t who;

	if (!trace_actor(w, chunk, slot, &who))
		return;
	(void)who;
	if (slot->target_id > 2) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_REJECTED, 0);
		return;
	}
	note_trace_mode(w, slot);
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

static void trace_target_action(struct ecs_world *w, struct proto_map6_chunk *chunk,
				const struct proto_action *slot)
{
	uint32_t who;

	if (!trace_actor(w, chunk, slot, &who))
		return;
	(void)who;
	if (slot->target_id == 0) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_REJECTED, 0);
		return;
	}
	note_trace_target(w, slot);
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
}

/* Capability-request annex. Bytes are classified. No symbol is called. */

#define CAP_DEPTH_MAX 8

struct cap_src {
	const uint8_t *p;
	uint32_t n;
	uint32_t i;
	int depth;
	int bad;
};

struct cap_form {
	int schema_set;
	int tick_set;
	int seq_set;
	int agent_set;
	int world_set;
	int aver_set;
	int expiry_set;
	int afford_set;
	int args_set;
	int pre_set;
	int con_set;
	int token_set;
	int sketch_set;
	int cursor_set;
	int target_set;
	int afford; /* 1 move-to, 2 harvest, 3 deposit, 0 other symbol */
	uint64_t schema;
	uint64_t sim_tick;
	uint64_t seq;
	uint64_t agent_id;
	uint64_t world_version;
	uint64_t agent_version;
	uint64_t expiry;
	uint64_t target;
	char token[PROTO_RESUME_TOKEN_MAX];
	uint16_t token_len;
};

static int cap_sym_char(uint8_t c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
	       (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ':' || c == '/';
}

static int cap_forbidden(int c)
{
	return c == '.' || c == '\'' || c == '`' || c == ',' || c == '#' || c == ';';
}

static void cap_ws(struct cap_src *in)
{
	while (in->i < in->n) {
		uint8_t c = in->p[in->i];

		if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
			break;
		in->i++;
	}
}

static int cap_peek(struct cap_src *in)
{
	cap_ws(in);
	if (in->i >= in->n)
		return -1;
	return in->p[in->i];
}

/* 0 stored. 1 longer than the buffer, consumed. -1 not a symbol. */
static int cap_symbol(struct cap_src *in, char *buf, uint32_t cap)
{
	uint32_t n = 0;
	int c;

	c = cap_peek(in);
	if (c < 0 || !cap_sym_char((uint8_t)c))
		return -1;
	while (in->i < in->n && cap_sym_char(in->p[in->i])) {
		if (buf != NULL && n + 1u < cap)
			buf[n] = (char)in->p[in->i];
		n++;
		in->i++;
	}
	if (buf == NULL || n + 1u >= cap)
		return 1;
	buf[n] = 0;
	return 0;
}

static int cap_u64(struct cap_src *in, uint64_t *out)
{
	uint64_t v = 0;
	int any = 0;
	int c;

	c = cap_peek(in);
	if (c < '0' || c > '9')
		return -1;
	while (in->i < in->n) {
		uint8_t ch = in->p[in->i];
		uint64_t d;

		if (ch < '0' || ch > '9')
			break;
		d = (uint64_t)(ch - '0');
		if (v > (UINT64_MAX - d) / 10u)
			return -1;
		v = v * 10u + d;
		any = 1;
		in->i++;
	}
	if (!any)
		return -1;
	*out = v;
	return 0;
}

/* store copies at most PROTO_RESUME_TOKEN_MAX bytes. *len is the real length. */
static int cap_string(struct cap_src *in, char *buf, uint16_t *len, int store)
{
	uint32_t n = 0;
	int c;

	c = cap_peek(in);
	if (c != '"')
		return -1;
	in->i++;
	while (in->i < in->n) {
		uint8_t ch = in->p[in->i++];

		if (ch == '\\')
			return -1;
		if (ch == '"') {
			if (len != NULL)
				*len = (uint16_t)n;
			return 0;
		}
		if (store && buf != NULL && n < PROTO_RESUME_TOKEN_MAX)
			buf[n] = (char)ch;
		n++;
		if (n > PROTO_CAPABILITY_MAX)
			return -1;
	}
	return -1;
}

static void cap_skip_value(struct cap_src *in);

static void cap_skip_list(struct cap_src *in)
{
	int c;

	if (in->bad)
		return;
	c = cap_peek(in);
	if (c != '(') {
		in->bad = 1;
		return;
	}
	in->i++;
	in->depth++;
	if (in->depth > CAP_DEPTH_MAX) {
		in->bad = 1;
		return;
	}
	for (;;) {
		if (in->bad)
			return;
		c = cap_peek(in);
		if (c < 0) {
			in->bad = 1;
			return;
		}
		if (c == ')') {
			in->i++;
			in->depth--;
			return;
		}
		cap_skip_value(in);
	}
}

static void cap_skip_value(struct cap_src *in)
{
	int c;

	if (in->bad)
		return;
	c = cap_peek(in);
	if (c < 0 || c == ')' || cap_forbidden(c)) {
		in->bad = 1;
		return;
	}
	if (c == '(') {
		cap_skip_list(in);
		return;
	}
	if (c == '"') {
		if (cap_string(in, NULL, NULL, 0) != 0)
			in->bad = 1;
		return;
	}
	if (c >= '0' && c <= '9') {
		uint64_t v;

		if (cap_u64(in, &v) != 0)
			in->bad = 1;
		return;
	}
	if (cap_sym_char((uint8_t)c)) {
		if (cap_symbol(in, NULL, 0) < 0)
			in->bad = 1;
		return;
	}
	in->bad = 1;
}

static int cap_one_int(struct cap_src *in, int *flag, uint64_t *dst)
{
	if (*flag) {
		in->bad = 1;
		return -1;
	}
	if (cap_u64(in, dst) != 0) {
		in->bad = 1;
		return -1;
	}
	*flag = 1;
	return 0;
}

static int cap_arguments(struct cap_src *in, struct cap_form *form)
{
	int c;

	c = cap_peek(in);
	if (c != '(') {
		in->bad = 1;
		return -1;
	}
	in->i++;
	in->depth++;
	if (in->depth > CAP_DEPTH_MAX) {
		in->bad = 1;
		return -1;
	}
	for (;;) {
		char key[64];
		int rc;

		if (in->bad)
			return -1;
		c = cap_peek(in);
		if (c < 0) {
			in->bad = 1;
			return -1;
		}
		if (c == ')') {
			in->i++;
			in->depth--;
			return 0;
		}
		rc = cap_symbol(in, key, sizeof key);
		if (rc < 0) {
			in->bad = 1;
			return -1;
		}
		if (rc > 0) {
			cap_skip_value(in);
			continue;
		}
		if (strcmp(key, ":target") == 0) {
			if (cap_one_int(in, &form->target_set, &form->target) != 0)
				return -1;
			continue;
		}
		cap_skip_value(in);
	}
}

static int cap_bind(struct cap_src *in, struct cap_form *form, const char *key)
{
	if (strcmp(key, ":schema-version") == 0)
		return cap_one_int(in, &form->schema_set, &form->schema);
	if (strcmp(key, ":sim-tick") == 0)
		return cap_one_int(in, &form->tick_set, &form->sim_tick);
	if (strcmp(key, ":seq") == 0)
		return cap_one_int(in, &form->seq_set, &form->seq);
	if (strcmp(key, ":agent-id") == 0)
		return cap_one_int(in, &form->agent_set, &form->agent_id);
	if (strcmp(key, ":world-version") == 0)
		return cap_one_int(in, &form->world_set, &form->world_version);
	if (strcmp(key, ":agent-version") == 0)
		return cap_one_int(in, &form->aver_set, &form->agent_version);
	if (strcmp(key, ":expiry") == 0)
		return cap_one_int(in, &form->expiry_set, &form->expiry);
	if (strcmp(key, ":affordance-id") == 0) {
		char sym[64];
		int rc;

		if (form->afford_set) {
			in->bad = 1;
			return -1;
		}
		rc = cap_symbol(in, sym, sizeof sym);
		if (rc != 0) {
			in->bad = 1;
			return -1;
		}
		form->afford_set = 1;
		if (strcmp(sym, "move-to") == 0)
			form->afford = 1;
		else if (strcmp(sym, "harvest") == 0)
			form->afford = 2;
		else if (strcmp(sym, "deposit") == 0)
			form->afford = 3;
		else
			form->afford = 0;
		return 0;
	}
	if (strcmp(key, ":arguments") == 0) {
		if (form->args_set) {
			in->bad = 1;
			return -1;
		}
		if (cap_arguments(in, form) != 0)
			return -1;
		form->args_set = 1;
		return 0;
	}
	if (strcmp(key, ":preconditions") == 0 || strcmp(key, ":constraints") == 0) {
		int *flag = strcmp(key, ":preconditions") == 0 ? &form->pre_set : &form->con_set;

		if (*flag) {
			in->bad = 1;
			return -1;
		}
		cap_skip_list(in);
		if (in->bad)
			return -1;
		*flag = 1;
		return 0;
	}
	if (strcmp(key, ":resume-token") == 0) {
		if (form->token_set) {
			in->bad = 1;
			return -1;
		}
		if (cap_string(in, form->token, &form->token_len, 1) != 0) {
			in->bad = 1;
			return -1;
		}
		form->token_set = 1;
		return 0;
	}
	if (strcmp(key, ":sketch-id") == 0 || strcmp(key, ":cursor") == 0) {
		int *flag = strcmp(key, ":sketch-id") == 0 ? &form->sketch_set : &form->cursor_set;

		if (*flag) {
			in->bad = 1;
			return -1;
		}
		if (cap_string(in, NULL, NULL, 0) != 0) {
			in->bad = 1;
			return -1;
		}
		*flag = 1;
		return 0;
	}
	cap_skip_value(in);
	return in->bad ? -1 : 0;
}

static int cap_complete(const struct cap_form *form)
{
	return form->schema_set && form->tick_set && form->seq_set && form->agent_set &&
	       form->world_set && form->aver_set && form->expiry_set && form->afford_set &&
	       form->args_set && form->target_set && form->pre_set && form->con_set &&
	       form->sketch_set && form->cursor_set;
}

/* 0 is this packet. -1 is not. A partial form may already hold a token. */
static int cap_parse(const uint8_t *bytes, uint32_t n, struct cap_form *form)
{
	struct cap_src in;
	char head[64];
	int c;

	memset(&in, 0, sizeof in);
	in.p = bytes;
	in.n = n;
	c = cap_peek(&in);
	if (c != '(')
		return -1;
	in.i++;
	in.depth = 1;
	if (in.depth > CAP_DEPTH_MAX)
		return -1;
	/* The wire head is the keyword :capability-request. eval is not a call. */
	if (cap_symbol(&in, head, sizeof head) != 0 || strcmp(head, ":capability-request") != 0)
		return -1;
	for (;;) {
		char key[64];
		int rc;

		c = cap_peek(&in);
		if (c < 0)
			return -1;
		if (c == ')') {
			in.i++;
			in.depth--;
			break;
		}
		rc = cap_symbol(&in, key, sizeof key);
		if (rc != 0)
			return -1;
		if (cap_bind(&in, form, key) != 0)
			return -1;
	}
	if (cap_peek(&in) >= 0)
		return -1;
	return 0;
}

static const char *cap_reason_word(uint16_t reason)
{
	switch (reason) {
	case PROTO_VIEW_REJECT_BAD_TOKEN:
		return "bad-token";
	case PROTO_VIEW_REJECT_NOT_ALLOWED:
		return "not-allowed";
	case PROTO_VIEW_REJECT_FLOOD:
		return "flood";
	case PROTO_VIEW_REJECT_BAD_FIELD:
		return "bad-field";
	case PROTO_VIEW_REJECT_QUEUE_FULL:
		return "queue-full";
	case PROTO_VIEW_REJECT_STALE:
		return "stale";
	case PROTO_VIEW_REJECT_EXPIRED:
		return "expired";
	case PROTO_VIEW_REJECT_BAD_SCHEMA:
		return "bad-schema";
	case PROTO_VIEW_REJECT_UNKNOWN:
		return "unknown";
	case PROTO_VIEW_REJECT_BUSY:
		return "busy";
	default:
		return "reject";
	}
}

/* The result prefix can be full and still drop the reject flag.
 * This row is the record. action_id stays the capability. Rank
 * stays 7, so the history log does not keep it.
 */
static void note_cap_reject(struct ecs_world *w, const struct proto_action *slot,
			    uint16_t reason, const struct cap_form *form)
{
	struct sim_event ev;
	int n;

	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_COMMAND_REJECTED;
	if (slot->actor_id != 0) {
		ev.actor_id = slot->actor_id;
		ev.have_actor = 1;
	}
	ev.action_id = slot->action_id;
	ev.have_action = 1;
	if (form != NULL && form->target_set && form->target != 0) {
		ev.target_id = form->target;
		ev.have_target = 1;
	}
	put_detail(&ev, cap_reason_word(reason));
	if (form != NULL && form->tick_set) {
		n = snprintf(ev.old_value, sizeof ev.old_value, "%llu",
			     (unsigned long long)form->sim_tick);
		if (n > 0 && (size_t)n < sizeof ev.old_value)
			ev.have_old = 1;
	}
	if (form != NULL && form->expiry_set) {
		n = snprintf(ev.new_value, sizeof ev.new_value, "%llu",
			     (unsigned long long)form->expiry);
		if (n > 0 && (size_t)n < sizeof ev.new_value)
			ev.have_new = 1;
	}
	stamp_event(&ev, w);
	emit_log(&ev);
}

static void cap_reject(struct ecs_world *w, const struct proto_action *slot, uint16_t reason,
		       const char *token, uint16_t token_len)
{
	struct proto_action note;
	struct proto_map6_result *row;
	uint32_t before;
	uint16_t copy_n;

	memset(&note, 0, sizeof note);
	note.seq = slot->seq;
	note.actor_id = slot->actor_id;
	note.action_id = slot->action_id;
	copy_n = token_len;
	if (copy_n > PROTO_RESUME_TOKEN_MAX)
		copy_n = (uint16_t)PROTO_RESUME_TOKEN_MAX;
	note.token_len = copy_n;
	if (copy_n != 0 && token != NULL)
		memcpy(note.resume_token, token, copy_n);
	before = w->result_n;
	push_result(w, &note, reason, 0);
	if (w->result_n == before)
		return;
	row = &w->results[w->result_n - 1u];
	row->reserved1 = 1;
	row->token_len = token_len;
}

static void cap_fail_field(struct ecs_world *w, const struct proto_action *slot,
			   const struct cap_form *form)
{
	int echo = form->token_set && form->token_len >= 1 &&
		   form->token_len <= PROTO_RESUME_TOKEN_MAX;

	note_cap_reject(w, slot, (uint16_t)PROTO_VIEW_REJECT_BAD_FIELD, form);
	cap_reject(w, slot, (uint16_t)PROTO_VIEW_REJECT_BAD_FIELD, echo ? form->token : NULL,
		   echo ? form->token_len : 0);
}

static void cap_reject_form(struct ecs_world *w, const struct proto_action *slot, uint16_t reason,
			    const struct cap_form *form)
{
	note_cap_reject(w, slot, reason, form);
	if (form->token_set)
		cap_reject(w, slot, reason, form->token, form->token_len);
	else
		cap_reject(w, slot, reason, NULL, 0);
}

static int cap_cheby(int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
	int32_t dx = x0 > x1 ? x0 - x1 : x1 - x0;
	int32_t dy = y0 > y1 ? y0 - y1 : y1 - y0;

	return dx > dy ? (int)dx : (int)dy;
}

/* Indices match north, west, south, east. Heading is the longer axis.
 * |line_x| >= |line_y| is east or west. Right of east is south, of west
 * is north, of north is east, of south is west. A tied candidate yields
 * to the right-hand cardinal, then the left, then the earlier scan.
 */
static int keep_right_replaces(int cand, int best, int32_t line_x, int32_t line_y)
{
	int32_t ax = line_x < 0 ? -line_x : line_x;
	int32_t ay = line_y < 0 ? -line_y : line_y;
	int right;
	int left;

	if (best < 0)
		return 1;
	if (ax == 0 && ay == 0)
		return 0;
	if (ax >= ay) {
		if (line_x >= 0) {
			right = 2;
			left = 0;
		} else {
			right = 0;
			left = 2;
		}
	} else if (line_y >= 0) {
		right = 3;
		left = 1;
	} else {
		right = 1;
		left = 3;
	}
	if (cand == right)
		return 1;
	if (best == right)
		return 0;
	if (cand == left)
		return 1;
	return 0;
}

/* 1 already in range. 0 one cardinal in *action. 2 no step.
 * Distances run backward from the Chebyshev ring so every
 * shortest first step is visible. The kept step is the one
 * closest to the line from the actor to the target. Equal
 * cross-track keeps the smaller remaining axis. A remaining
 * tie keeps the right-hand side of the goal heading, then the
 * left, then north, west, south, east. The actor cell itself
 * stays traversable.
 */
static int cap_toward(struct ecs_world *w, uint32_t self, int32_t tx, int32_t ty,
		      uint16_t *action)
{
	int32_t sx = w->x[self];
	int32_t sy = w->y[self];
	int dist[RULESET6_SIDE * RULESET6_SIDE];
	int queue[RULESET6_SIDE * RULESET6_SIDE];
	int qh = 0;
	int qt = 0;
	int start;
	int best = -1;
	int best_cross = 0;
	int best_span = 0;
	int32_t line_x;
	int32_t line_y;
	static const int dxs[4] = {0, -1, 0, 1};
	static const int dys[4] = {1, 0, -1, 0};
	static const uint16_t acts[4] = {
		(uint16_t)PROTO_ACTION_W, (uint16_t)PROTO_ACTION_A,
		(uint16_t)PROTO_ACTION_S, (uint16_t)PROTO_ACTION_D
	};
	int32_t y;
	int32_t x;

	if (cap_cheby(sx, sy, tx, ty) <= 1)
		return 1;
	if (sx < 0 || sy < 0 || sx >= RULESET6_SIDE || sy >= RULESET6_SIDE)
		return 2;
	memset(dist, 0xff, sizeof dist);
	for (y = ty - 1; y <= ty + 1; y++) {
		for (x = tx - 1; x <= tx + 1; x++) {
			int ni;
			uint16_t code;
			uint32_t detail;

			if (x < 0 || y < 0 || x >= RULESET6_SIDE || y >= RULESET6_SIDE)
				continue;
			if (!cell_enterable(w, self, x, y, &code, &detail))
				continue;
			ni = (int)y * RULESET6_SIDE + (int)x;
			if (dist[ni] != -1)
				continue;
			dist[ni] = 0;
			queue[qt++] = ni;
		}
	}
	while (qh < qt) {
		int cur = queue[qh++];
		int cx = cur % RULESET6_SIDE;
		int cy = cur / RULESET6_SIDE;
		int d;

		for (d = 0; d < 4; d++) {
			int nx = cx + dxs[d];
			int ny = cy + dys[d];
			int ni;
			uint16_t code;
			uint32_t detail;

			if (nx < 0 || ny < 0 || nx >= RULESET6_SIDE || ny >= RULESET6_SIDE)
				continue;
			ni = ny * RULESET6_SIDE + nx;
			if (dist[ni] != -1)
				continue;
			if ((nx != (int)sx || ny != (int)sy) &&
			    !cell_enterable(w, self, nx, ny, &code, &detail))
				continue;
			dist[ni] = dist[cur] + 1;
			queue[qt++] = ni;
		}
	}
	start = (int)sy * RULESET6_SIDE + (int)sx;
	if (dist[start] < 0)
		return 2;
	line_x = tx - sx;
	line_y = ty - sy;
	for (x = 0; x < 4; x++) {
		int nx = (int)sx + dxs[x];
		int ny = (int)sy + dys[x];
		int ni;
		int cross;
		int span;

		if (nx < 0 || ny < 0 || nx >= RULESET6_SIDE || ny >= RULESET6_SIDE)
			continue;
		ni = ny * RULESET6_SIDE + nx;
		if (dist[ni] < 0 || dist[ni] != dist[start] - 1)
			continue;
		cross = (int)line_x * dys[x] - (int)line_y * dxs[x];
		if (cross < 0)
			cross = -cross;
		span = dxs[x] != 0 ? (line_x < 0 ? -(int)line_x : (int)line_x)
				    : (line_y < 0 ? -(int)line_y : (int)line_y);
		if (best < 0 || cross < best_cross || (cross == best_cross && span < best_span) ||
		    (cross == best_cross && span == best_span &&
		     keep_right_replaces((int)x, best, line_x, line_y))) {
			best = (int)x;
			best_cross = cross;
			best_span = span;
		}
	}
	if (best < 0)
		return 2;
	*action = acts[best];
	return 0;
}

static void cap_note(struct proto_action *act, const struct proto_action *slot,
		     const struct cap_form *form)
{
	memset(act, 0, sizeof *act);
	act->seq = slot->seq;
	act->actor_id = slot->actor_id;
	act->action_id = slot->action_id;
	act->token_len = form->token_len;
	if (form->token_len != 0)
		memcpy(act->resume_token, form->token, form->token_len);
}

static void cap_move(struct ecs_world *w, struct proto_map6_chunk *chunk,
		     const struct proto_action *slot, const struct cap_form *form)
{
	struct proto_action act;
	uint32_t self;
	uint32_t tgt;
	uint16_t step = 0;
	int reach;

	cap_note(&act, slot, form);
	act.target_id = form->target;
	/* Same body a direct step uses. A unit actor is not a login. */
	self = actor_body(w, slot->actor_id);
	if (self == ECS_NONE || (w->mask[self] & ECS_POS) == 0) {
		finish_action(w, chunk, &act, (uint16_t)PROTO_RESULT_NO_ACTOR, 0);
		return;
	}
	tgt = ecs_find(w, form->target);
	if (tgt == ECS_NONE || (w->mask[tgt] & ECS_POS) == 0) {
		finish_action(w, chunk, &act, (uint16_t)PROTO_RESULT_NO_TARGET, 0);
		return;
	}
	reach = cap_toward(w, self, w->x[tgt], w->y[tgt], &step);
	if (reach == 1) {
		finish_action(w, chunk, &act, (uint16_t)PROTO_RESULT_OK, 0);
		return;
	}
	if (reach != 0) {
		finish_action(w, chunk, &act, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	act.action_id = step;
	act.x = 0;
	act.y = 0;
	move_action(w, chunk, &act);
}

void ruleset6_drop_duplicate(void *state, const struct proto_action *slot)
{
	struct proto_map6_chunk *chunk = state;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL)
		return;
	finish_action(rs6, chunk, slot, (uint16_t)PROTO_RESULT_REJECTED, 0);
}

/* 0 when this packet is a harvest or deposit that would be applied.
 * *out is that verb. Nothing is recorded. The tick latch matches
 * apply_capability, which still records a move or a refusal.
 */
int ruleset6_capability_verb(void *state, const struct proto_action *slot,
			     const uint8_t *bytes, uint32_t nbytes,
			     struct proto_action *out)
{
	struct proto_map6_chunk *chunk = state;
	struct cap_form form;
	uint32_t who;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL || out == NULL)
		return 1;
	if (!tick_latched) {
		tick_blocked = paused;
		tick_latched = 1;
		tick_world = rs6->world_version;
	}
	memset(&form, 0, sizeof form);
	if (!proto_capability_bytes_ok(bytes, nbytes) || cap_parse(bytes, nbytes, &form) != 0 ||
	    !cap_complete(&form))
		return 1;
	if (form.schema != 1u)
		return 1;
	if (form.expiry <= rs6->sim_tick)
		return 1;
	who = actor_body(rs6, slot->actor_id);
	if (form.world_version < tick_world ||
	    (who != ECS_NONE && form.agent_version < rs6->agent_version[who]))
		return 1;
	if (form.afford != 2 && form.afford != 3)
		return 1;
	if (!form.token_set || form.token_len < 1 || form.token_len > PROTO_RESUME_TOKEN_MAX)
		return 1;
	if (tick_blocked)
		return 1;
	cap_note(out, slot, &form);
	out->action_id = form.afford == 2 ? (uint16_t)PROTO_ACTION_HARVEST
					  : (uint16_t)PROTO_ACTION_DEPOSIT;
	out->target_id = form.target;
	out->x = 0;
	out->y = 0;
	return 0;
}

void ruleset6_apply_capability(void *state, const struct proto_action *slot,
			       const uint8_t *bytes, uint32_t nbytes)
{
	struct proto_map6_chunk *chunk = state;
	struct cap_form form;
	struct proto_action act;
	uint32_t who;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL)
		return;
	if (!tick_latched) {
		tick_blocked = paused;
		tick_latched = 1;
		tick_world = rs6->world_version;
	}
	memset(&form, 0, sizeof form);
	if (!proto_capability_bytes_ok(bytes, nbytes) || cap_parse(bytes, nbytes, &form) != 0 ||
	    !cap_complete(&form)) {
		cap_fail_field(rs6, slot, &form);
		return;
	}
	if (form.schema != 1u) {
		cap_reject_form(rs6, slot, (uint16_t)PROTO_VIEW_REJECT_BAD_SCHEMA, &form);
		return;
	}
	if (form.expiry <= rs6->sim_tick) {
		cap_reject_form(rs6, slot, (uint16_t)PROTO_VIEW_REJECT_EXPIRED, &form);
		return;
	}
	/* world_version is the counter latched at tick open. A harvest
	 * or deposit later in this tick bumps the live counter and
	 * still leaves this packet current. agent_version is the
	 * body's own live counter.
	 */
	who = actor_body(rs6, slot->actor_id);
	if (form.world_version < tick_world ||
	    (who != ECS_NONE && form.agent_version < rs6->agent_version[who])) {
		cap_reject_form(rs6, slot, (uint16_t)PROTO_VIEW_REJECT_STALE, &form);
		return;
	}
	if (form.afford == 0) {
		cap_reject_form(rs6, slot, (uint16_t)PROTO_VIEW_REJECT_UNKNOWN, &form);
		return;
	}
	if (!form.token_set || form.token_len < 1 || form.token_len > PROTO_RESUME_TOKEN_MAX) {
		cap_reject_form(rs6, slot, (uint16_t)PROTO_VIEW_REJECT_BAD_FIELD, &form);
		return;
	}
	if (tick_blocked) {
		cap_note(&act, slot, &form);
		finish_action(rs6, chunk, &act, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	if (form.afford == 1) {
		cap_move(rs6, chunk, slot, &form);
		return;
	}
	cap_note(&act, slot, &form);
	act.action_id = form.afford == 2 ? (uint16_t)PROTO_ACTION_HARVEST
					 : (uint16_t)PROTO_ACTION_DEPOSIT;
	act.target_id = form.target;
	act.x = 0;
	act.y = 0;
	if (form.afford == 2)
		harvest_action(rs6, chunk, &act);
	else
		deposit_action(rs6, chunk, &act);
}

/* 0 is a current move-to and *target is set. Nothing is recorded.
 * 1 is not a move-to, including a parse that never closed, so
 * apply_capability records that field error once. 2 is a move-to
 * whose refusal is already recorded.
 */
int ruleset6_capability_move(void *state, const struct proto_action *slot,
			     const uint8_t *bytes, uint32_t nbytes, uint64_t *target)
{
	struct proto_map6_chunk *chunk = state;
	struct cap_form form;
	struct proto_action act;
	uint32_t who;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL || target == NULL)
		return 1;
	if (!tick_latched) {
		tick_blocked = paused;
		tick_latched = 1;
		tick_world = rs6->world_version;
	}
	memset(&form, 0, sizeof form);
	if (!proto_capability_bytes_ok(bytes, nbytes) || cap_parse(bytes, nbytes, &form) != 0)
		return 1;
	if (!form.afford_set || form.afford != 1)
		return 1;
	if (!cap_complete(&form)) {
		cap_fail_field(rs6, slot, &form);
		return 2;
	}
	if (form.schema != 1u) {
		cap_reject_form(rs6, slot, (uint16_t)PROTO_VIEW_REJECT_BAD_SCHEMA, &form);
		return 2;
	}
	if (form.expiry <= rs6->sim_tick) {
		cap_reject_form(rs6, slot, (uint16_t)PROTO_VIEW_REJECT_EXPIRED, &form);
		return 2;
	}
	who = actor_body(rs6, slot->actor_id);
	if (form.world_version < tick_world ||
	    (who != ECS_NONE && form.agent_version < rs6->agent_version[who])) {
		cap_reject_form(rs6, slot, (uint16_t)PROTO_VIEW_REJECT_STALE, &form);
		return 2;
	}
	if (!form.token_set || form.token_len < 1 || form.token_len > PROTO_RESUME_TOKEN_MAX) {
		cap_reject_form(rs6, slot, (uint16_t)PROTO_VIEW_REJECT_BAD_FIELD, &form);
		return 2;
	}
	if (tick_blocked) {
		cap_note(&act, slot, &form);
		finish_action(rs6, chunk, &act, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return 2;
	}
	*target = form.target;
	return 0;
}

void ruleset6_capability_finish(void *state, const struct proto_action *slot,
				const uint8_t *bytes, uint32_t nbytes, uint16_t code)
{
	struct proto_map6_chunk *chunk = state;
	struct cap_form form;
	struct proto_action act;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL)
		return;
	memset(&form, 0, sizeof form);
	if (!proto_capability_bytes_ok(bytes, nbytes) || cap_parse(bytes, nbytes, &form) != 0) {
		finish_action(rs6, chunk, slot, code, 0);
		return;
	}
	cap_note(&act, slot, &form);
	act.target_id = form.target;
	act.x = 0;
	act.y = 0;
	finish_action(rs6, chunk, &act, code, 0);
}

int ruleset6_capability_cardinal(const struct proto_action *slot, const uint8_t *bytes,
				 uint32_t nbytes, uint16_t action, struct proto_action *out)
{
	struct cap_form form;

	if (slot == NULL || out == NULL)
		return -1;
	memset(&form, 0, sizeof form);
	if (!proto_capability_bytes_ok(bytes, nbytes) || cap_parse(bytes, nbytes, &form) != 0)
		return -1;
	cap_note(out, slot, &form);
	out->action_id = action;
	out->target_id = form.target;
	out->x = 0;
	out->y = 0;
	return 0;
}

int ruleset6_enterable(void *state, uint64_t mover, int32_t x, int32_t y)
{
	uint32_t self = ECS_NONE;
	uint16_t code;
	uint32_t detail;

	ruleset6_use(state);
	if (rs6 == NULL)
		return 0;
	if (mover != 0) {
		uint32_t found = ecs_find(rs6, mover);

		if (found != ECS_NONE)
			self = found;
	}
	return cell_enterable(rs6, self, x, y, &code, &detail);
}

/* Communication posts this when the caste socket registers.
 * No result, no version bump, no store write.
 */
static void claim_action(struct ecs_world *w, const struct proto_action *slot)
{
	uint64_t owner;
	uint32_t caste;
	uint32_t i;

	owner = slot->reserved1;
	caste = (uint32_t)slot->target_id;
	if (caste == 0 || slot->target_id > 2147483647ull ||
	    owner < PROTO_AGENT_ACTOR_BASE || owner >= PROTO_PLAYER_OBJECT_BASE)
		return;
	for (i = 0; i < w->n; i++) {
		uint32_t body = w->dense[i];

		if (!unit_body(w, body) || w->caste_id[body] != caste)
			continue;
		w->owner_account[body] = owner;
	}
}

static void ruleset6_apply(void *state, const struct proto_action *slot)
{
	struct proto_map6_chunk *chunk = state;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL)
		return;
	if (tick_close(slot)) {
		uint64_t tick = rs6->sim_tick;
		uint64_t generation = rs6->generation;

		tick_latched = 0;
		rs6->sim_tick++;
		afford_rebuild(rs6);
		rs6->generation++;
		note_rebuilt(tick, generation, rs6->world_version);
		project(rs6, chunk);
		write_publish(rs6, chunk);
		/* result_n stays. The prefix is the newest
		 * PROTO_MAP6_RESULT_KEEP rows, so a harvest echo is
		 * still in the next publish.
		 */
		return;
	}
	if (!tick_latched) {
		tick_blocked = paused;
		tick_latched = 1;
		tick_world = rs6->world_version;
	}
	/* The rest of this tick stays closed after pause or while the
	 * tick opened paused. Unpause clears the flag for the next
	 * publish and leaves this batch unapplied. ENTER, LEAVE, the
	 * trace commands, birth, claim, and a game master's kick,
	 * destroy, death, scan, create, and modify-terrain still run.
	 */
	if (tick_blocked &&
	    slot->action_id != (uint16_t)PROTO_ACTION_PAUSE &&
	    slot->action_id != (uint16_t)PROTO_ACTION_UNPAUSE &&
	    slot->action_id != (uint16_t)PROTO_ACTION_ENTER &&
	    slot->action_id != (uint16_t)PROTO_ACTION_LEAVE &&
	    slot->action_id != (uint16_t)PROTO_ACTION_TRACE_MODE &&
	    slot->action_id != (uint16_t)PROTO_ACTION_TRACE_TARGET &&
	    slot->action_id != (uint16_t)PROTO_ACTION_SPAWNUNIT &&
	    slot->action_id != (uint16_t)PROTO_ACTION_CLAIM &&
	    !gm_edit(slot->action_id)) {
		finish_action(rs6, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
		return;
	}
	if (slot->action_id == PROTO_ACTION_ENTER)
		enter_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_LEAVE)
		leave_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_PAUSE)
		pause_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_UNPAUSE)
		unpause_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_W || slot->action_id == PROTO_ACTION_A ||
		 slot->action_id == PROTO_ACTION_S || slot->action_id == PROTO_ACTION_D)
		move_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_HARVEST)
		harvest_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_DEPOSIT)
		deposit_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_WITHDRAW)
		withdraw_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_KICK)
		kick_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_DESTROY)
		destroy_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_SCAN)
		scan_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_CREATE)
		create_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_SPAWNUNIT)
		birth_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_DEATH)
		death_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_CLAIM)
		claim_action(rs6, slot);
	else if (slot->action_id == PROTO_ACTION_MODIFY_TERRAIN)
		terrain_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_PICKUP)
		pickup_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_DROP)
		drop_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_TRACE_MODE)
		trace_mode_action(rs6, chunk, slot);
	else if (slot->action_id == PROTO_ACTION_TRACE_TARGET)
		trace_target_action(rs6, chunk, slot);
	else
		finish_action(rs6, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0);
}

static int image_push(uint16_t *ids, uint32_t *n, uint32_t cap, uint16_t action)
{
	uint32_t i;

	for (i = 0; i < *n; i++) {
		if (ids[i] == action)
			return 0;
	}
	if (*n >= cap)
		return -1;
	ids[(*n)++] = action;
	return 0;
}

static int image_near(int32_t ax, int32_t ay, int32_t bx, int32_t by)
{
	int32_t dx = ax - bx;
	int32_t dy = ay - by;

	if (dx < 0)
		dx = -dx;
	if (dy < 0)
		dy = -dy;
	return dx <= 1 && dy <= 1;
}

static uint32_t image_terrain(const struct proto_map6_chunk *image, int32_t x, int32_t y)
{
	const struct proto_map6_cell *cells = (const struct proto_map6_cell *)(image + 1);
	uint32_t i;

	for (i = 0; i < image->cell_count && i < PROTO_MAP6_CELL_CAP; i++) {
		if (cells[i].x == x && cells[i].y == y)
			return cells[i].terrain_id;
	}
	return 0;
}

static int image_blocked(const struct proto_map_object *objs, uint32_t nobj, int32_t x, int32_t y,
			 uint64_t self)
{
	uint32_t i;

	for (i = 0; i < nobj; i++) {
		if (objs[i].object_id == self)
			continue;
		if ((objs[i].flags & (uint32_t)PROTO_OBJECT_CARRIED) != 0)
			continue;
		if (objs[i].x == x && objs[i].y == y)
			return 1;
	}
	return 0;
}

static const struct proto_map6_cargo_pack *image_pack(const struct proto_map6_cargos *cargos,
						      uint64_t key)
{
	uint32_t i;
	uint32_t n;

	if (cargos == NULL)
		return NULL;
	n = cargos->pack_count;
	if (n > PROTO_MAP6_CARGO_PACKS)
		n = PROTO_MAP6_CARGO_PACKS;
	for (i = 0; i < n; i++) {
		if (cargos->packs[i].account_id == key)
			return &cargos->packs[i];
	}
	return NULL;
}

static int image_container(uint32_t kind)
{
	return kind == RULESET6_KIND_HALL || kind == RULESET6_KIND_BAG ||
	       kind == RULESET6_KIND_PLAYER || kind == RULESET6_KIND_DEAD_PLAYER ||
	       kind == RULESET6_KIND_UNIT || kind == RULESET6_KIND_DEAD_UNIT;
}

/* Action ids this one leaf image offers the observer. Cross-leaf
 * targets are added by communication from the stitched window.
 */
static int ruleset6_legal_map(const struct proto_map6_chunk *image, uint64_t observer_id,
			  uint16_t *ids, uint32_t *count)
{
	const struct proto_map_object *objs;
	const struct proto_map_object *self = NULL;
	const struct proto_map6_cargos *cargos;
	const struct proto_map6_cargo_pack *mine;
	uint32_t nobj;
	uint32_t i;
	uint32_t n = 0;
	uint32_t cap;
	uint64_t pack_key = 0;
	int gm;
	int player;
	int paused_map;
	static const int32_t step_x[4] = {0, -1, 0, 1};
	static const int32_t step_y[4] = {1, 0, -1, 0};
	static const uint16_t step_id[4] = {
		PROTO_ACTION_W, PROTO_ACTION_A, PROTO_ACTION_S, PROTO_ACTION_D
	};

	if (image == NULL || ids == NULL || count == NULL)
		return -1;
	if (image->magic != PROTO_MAP6_MAGIC || image->version != PROTO_MAP6_VERSION)
		return -1;
	cap = *count;
	nobj = image->object_count;
	if (nobj > PROTO_MAP6_OBJECT_CAP)
		return -1;
	objs = (const struct proto_map_object *)((const unsigned char *)(image + 1) +
						 (size_t)image->cell_count *
							 sizeof(struct proto_map6_cell));
	for (i = 0; i < nobj; i++) {
		if (objs[i].actor_id == observer_id ||
		    objs[i].object_id == PROTO_PLAYER_OBJECT_BASE + observer_id) {
			self = &objs[i];
			break;
		}
	}
	if (self == NULL) {
		*count = 0;
		return 0;
	}
	gm = (self->flags & (uint32_t)PROTO_OBJECT_GM) != 0;
	player = self->designation_id == RULESET6_KIND_PLAYER ||
		 self->designation_id == RULESET6_KIND_DEAD_PLAYER;
	paused_map = (image->flags & (uint32_t)PROTO_MAP_PAUSED) != 0;
	cargos = cargos_of(image);
	if (self->actor_id >= PROTO_UNIT_ACTOR_BASE)
		pack_key = self->actor_id;
	else if (self->object_id >= PROTO_PLAYER_OBJECT_BASE)
		pack_key = self->object_id - PROTO_PLAYER_OBJECT_BASE;
	mine = image_pack(cargos, pack_key);
	if (!paused_map || gm) {
		for (i = 0; i < 4u; i++) {
			int32_t x = self->x + step_x[i];
			int32_t y = self->y + step_y[i];
			uint32_t terrain = image_terrain(image, x, y);

			if (terrain == 0 || terrain == PROTO_TERRAIN_WATER ||
			    terrain == PROTO_TERRAIN_MOUNTAIN)
				continue;
			if (image_blocked(objs, nobj, x, y, self->object_id))
				continue;
			if (image_push(ids, &n, cap, step_id[i]) != 0)
				return -1;
		}
	}
	if (mine != NULL && mine->count < mine->cap) {
		for (i = 0; i < nobj; i++) {
			uint32_t kind = objs[i].designation_id;

			if ((objs[i].flags & (uint32_t)PROTO_OBJECT_CARRIED) != 0)
				continue;
			if (!image_near(self->x, self->y, objs[i].x, objs[i].y))
				continue;
			if (kind == RULESET6_KIND_DEER) {
				if (image_push(ids, &n, cap, (uint16_t)PROTO_ACTION_HARVEST) != 0)
					return -1;
			}
			if (kind != 0 && kind != RULESET6_KIND_HALL &&
			    image_push(ids, &n, cap, (uint16_t)PROTO_ACTION_PICKUP) != 0)
				return -1;
			if (image_container(kind) && objs[i].object_id != self->object_id) {
				uint64_t key;

				if (kind == RULESET6_KIND_HALL || kind == RULESET6_KIND_BAG)
					key = proto_cargo_container_key(objs[i].object_id);
				else if (objs[i].object_id >= PROTO_PLAYER_OBJECT_BASE)
					key = objs[i].object_id - PROTO_PLAYER_OBJECT_BASE;
				else
					key = objs[i].actor_id;
				const struct proto_map6_cargo_pack *pack = image_pack(cargos, key);

				if (pack != NULL && pack->count > 0 &&
				    image_push(ids, &n, cap, (uint16_t)PROTO_ACTION_WITHDRAW) != 0)
					return -1;
			}
		}
	}
	if (mine != NULL && mine->count > 0) {
		uint32_t halls = 0;

		if (image_push(ids, &n, cap, (uint16_t)PROTO_ACTION_DROP) != 0)
			return -1;
		for (i = 0; i < nobj; i++) {
			uint32_t kind = objs[i].designation_id;
			const struct proto_map6_cargo_pack *pack;

			if ((objs[i].flags & (uint32_t)PROTO_OBJECT_CARRIED) != 0)
				continue;
			if (kind != RULESET6_KIND_HALL && kind != RULESET6_KIND_BAG)
				continue;
			if (!image_near(self->x, self->y, objs[i].x, objs[i].y))
				continue;
			pack = image_pack(cargos, proto_cargo_container_key(objs[i].object_id));
			if (pack == NULL || pack->count >= pack->cap)
				continue;
			halls++;
		}
		if (halls == 1 &&
		    image_push(ids, &n, cap, (uint16_t)PROTO_ACTION_DEPOSIT) != 0)
			return -1;
	}
	if (gm) {
		static const uint16_t gm_ids[] = {
			PROTO_ACTION_KICK, PROTO_ACTION_DESTROY, PROTO_ACTION_DEATH,
			PROTO_ACTION_SCAN, PROTO_ACTION_CREATE, PROTO_ACTION_MODIFY_TERRAIN
		};

		for (i = 0; i < 6u; i++) {
			if (image_push(ids, &n, cap, gm_ids[i]) != 0)
				return -1;
		}
		if ((image->flags & (uint32_t)PROTO_MAP_TRACE) != 0) {
			if (image_push(ids, &n, cap, (uint16_t)PROTO_ACTION_TRACE_MODE) != 0 ||
			    image_push(ids, &n, cap, (uint16_t)PROTO_ACTION_TRACE_TARGET) != 0)
				return -1;
		}
	}
	if (player &&
	    (((image->flags & (uint32_t)PROTO_MAP_PAUSE_ANY) != 0) ||
	     (gm && (image->flags & (uint32_t)PROTO_MAP_PAUSE_GM) != 0))) {
		uint16_t pause_id = paused_map ? (uint16_t)PROTO_ACTION_UNPAUSE
					       : (uint16_t)PROTO_ACTION_PAUSE;

		if (image_push(ids, &n, cap, pause_id) != 0)
			return -1;
	}
	*count = n;
	return 0;
}

struct rs6_buf {
	unsigned char *p;
	size_t n;
	size_t cap;
};

static int buf_add(struct rs6_buf *b, const void *src, size_t n)
{
	if (b->n + n > b->cap) {
		size_t cap = b->cap == 0 ? 256u : b->cap;
		unsigned char *grown;

		while (cap < b->n + n) {
			if (cap > (SIZE_MAX / 2u))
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

static int emit_comp(struct rs6_buf *b, uint16_t type, const void *payload, uint16_t sz)
{
	struct proto_comp_hdr hdr;

	hdr.type = type;
	hdr.size = sz;
	if (buf_add(b, &hdr, sizeof hdr) != 0)
		return -1;
	return buf_add(b, payload, sz);
}

static int emit_entity(struct rs6_buf *b, const struct ecs_world *w, uint32_t slot)
{
	unsigned char prefix[PROTO_OBJ6_ENTITY_BYTES];
	uint16_t comps = 0;
	uint16_t zero = 0;
	int pos = (w->mask[slot] & ECS_POS) != 0;
	int kind = (w->mask[slot] & ECS_KIND) != 0;
	int name = (w->mask[slot] & ECS_NAME) != 0;
	int qty = (w->mask[slot] & ECS_QTY) != 0;
	int cap = (w->mask[slot] & ECS_CAP) != 0;
	int inv = (w->mask[slot] & ECS_INV) != 0;
	int player = (w->mask[slot] & ECS_PLAYER) != 0;
	int agent = (w->mask[slot] & (ECS_VITALS | ECS_IDENTITY)) ==
		    (ECS_VITALS | ECS_IDENTITY);

	if (pos)
		comps++;
	if (kind)
		comps++;
	if (name)
		comps++;
	if (qty)
		comps++;
	if (cap)
		comps++;
	if (inv)
		comps++;
	if (player)
		comps++;
	if (agent)
		comps = (uint16_t)(comps + 2u);
	memset(prefix, 0, sizeof prefix);
	memcpy(prefix, &w->id[slot], sizeof w->id[slot]);
	memcpy(prefix + 8, &comps, sizeof comps);
	memcpy(prefix + 10, &zero, sizeof zero);
	if (buf_add(b, prefix, sizeof prefix) != 0)
		return -1;
	if (pos) {
		unsigned char payload[8];

		memcpy(payload, &w->x[slot], 4);
		memcpy(payload + 4, &w->y[slot], 4);
		if (emit_comp(b, (uint16_t)PROTO_COMP_POSITION, payload, 8) != 0)
			return -1;
	}
	if (kind) {
		uint32_t v = w->kind[slot];

		if (emit_comp(b, (uint16_t)PROTO_COMP_KIND, &v, 4) != 0)
			return -1;
	}
	if (name) {
		unsigned char payload[2u + PROTO_MAP6_NAME_MAX + 3u];
		uint16_t len = w->name_len[slot];
		uint16_t sz;

		if (len > PROTO_MAP6_NAME_MAX)
			len = PROTO_MAP6_NAME_MAX;
		sz = (uint16_t)((2u + len + 3u) & ~3u);
		memset(payload, 0, sz);
		memcpy(payload, &len, sizeof len);
		if (len != 0)
			memcpy(payload + 2, w->name[slot], len);
		if (emit_comp(b, (uint16_t)PROTO_COMP_NAME, payload, sz) != 0)
			return -1;
	}
	if (qty) {
		int32_t v = w->qty[slot];

		if (emit_comp(b, (uint16_t)PROTO_COMP_QUANTITY, &v, 4) != 0)
			return -1;
	}
	if (cap) {
		int32_t v = w->capv[slot];

		if (emit_comp(b, (uint16_t)PROTO_COMP_CAPACITY, &v, 4) != 0)
			return -1;
	}
	if (inv) {
		unsigned char payload[4u + 8u * ECS_INV_CAP];
		uint32_t count = w->inv_n[slot];
		uint32_t i;
		uint16_t sz;

		if (count > ECS_INV_CAP)
			count = ECS_INV_CAP;
		sz = (uint16_t)(4u + count * 8u);
		memset(payload, 0, sz);
		memcpy(payload, &count, sizeof count);
		for (i = 0; i < count; i++)
			memcpy(payload + 4 + i * 8u, &w->inv[slot][i], 8);
		if (emit_comp(b, (uint16_t)PROTO_COMP_INVENTORY, payload, sz) != 0)
			return -1;
	}
	if (player) {
		uint64_t account = w->account[slot];

		if (emit_comp(b, (uint16_t)PROTO_COMP_ACCOUNT, &account, 8) != 0)
			return -1;
	}
	if (agent) {
		struct proto_comp_vitals vitals;
		struct proto_comp_identity ident;

		memset(&vitals, 0, sizeof vitals);
		memset(&ident, 0, sizeof ident);
		vitals.health = w->health[slot];
		vitals.thirst = w->thirst[slot];
		vitals.hunger = w->hunger[slot];
		ident.kind = w->ident_kind[slot];
		ident.singleton = w->ident_singleton[slot];
		ident.caste_len = w->caste_len[slot];
		ident.caste_id = w->caste_id[slot];
		ident.family_id = 0;
		ident.actor_id = w->ident_actor[slot];
		if (ident.caste_len > 32)
			ident.caste_len = 0;
		if (ident.caste_len != 0)
			memcpy(ident.caste, w->caste[slot], ident.caste_len);
		if (emit_comp(b, (uint16_t)PROTO_COMP_VITALS, &vitals,
			      (uint16_t)sizeof vitals) != 0)
			return -1;
		if (emit_comp(b, (uint16_t)PROTO_COMP_IDENTITY, &ident,
			      (uint16_t)sizeof ident) != 0)
			return -1;
	}
	return 0;
}

static void ruleset6_set_persist(int mode)
{
	int next;

	persist_on = (mode & 1) != 0;
	next = (mode >> 1) & 3;
	if (next > 2)
		next = 0;
	pause_mode = next;
	if (pause_mode == 0)
		paused = 0;
}

static void ruleset6_save_result(int ok)
{
	struct ruleset6_rt *rt;

	if (ok)
		return;
	if (tls_rt != NULL) {
		store_touch();
		return;
	}
	rt = __atomic_load_n(&saved_rt, __ATOMIC_RELAXED);
	if (rt != NULL)
		rt_mark_store(rt);
}

/* MAP6 cells currently in memory. The caller frees *bytes. */
static int emit_cells(unsigned char **bytes, size_t *nbytes)
{
	struct proto_map6_chunk hdr;
	unsigned char *buf;
	size_t n;

	n = sizeof hdr + (size_t)rs6->cell_count * sizeof(struct proto_map6_cell);
	buf = malloc(n);
	if (buf == NULL)
		return -1;
	memset(&hdr, 0, sizeof hdr);
	hdr.magic = PROTO_MAP6_MAGIC;
	hdr.version = (uint16_t)PROTO_MAP6_VERSION;
	hdr.generation = rs6->generation;
	hdr.world_gen = rs6->world_gen;
	hdr.cell_count = rs6->cell_count;
	memcpy(buf, &hdr, sizeof hdr);
	memcpy(buf + sizeof hdr, rs6->cells,
	       (size_t)rs6->cell_count * sizeof(struct proto_map6_cell));
	*bytes = buf;
	*nbytes = n;
	return 0;
}

/* OBJ6 entity set currently in memory, sorted by id. The caller frees *bytes. */
static int emit_entities(unsigned char **bytes, size_t *nbytes)
{
	struct rs6_buf buf;
	struct proto_obj6_chunk hdr;
	uint32_t order[ECS_MAX];
	uint32_t n;
	uint32_t i;
	uint64_t gen;

	memset(&buf, 0, sizeof buf);
	memset(&hdr, 0, sizeof hdr);
	if (buf_add(&buf, &hdr, sizeof hdr) != 0) {
		free(buf.p);
		return -1;
	}
	n = rs6->n;
	if (n > ECS_MAX)
		n = ECS_MAX;
	for (i = 0; i < n; i++)
		order[i] = rs6->dense[i];
	for (i = 1; i < n; i++) {
		uint32_t slot = order[i];
		uint32_t j = i;

		while (j > 0 && rs6->id[order[j - 1u]] > rs6->id[slot]) {
			order[j] = order[j - 1u];
			j--;
		}
		order[j] = slot;
	}
	for (i = 0; i < n; i++) {
		if (emit_entity(&buf, rs6, order[i]) != 0) {
			free(buf.p);
			return -1;
		}
	}
	memset(&hdr, 0, sizeof hdr);
	hdr.magic = PROTO_OBJ6_MAGIC;
	hdr.version = (uint16_t)PROTO_OBJ6_VERSION;
	hdr.entity_count = n;
	gen = rs6->generation;
	hdr.generation = gen > UINT32_MAX ? UINT32_MAX : (uint32_t)gen;
	memcpy(buf.p, &hdr, sizeof hdr);
	*bytes = buf.p;
	*nbytes = buf.n;
	return 0;
}

/* STR6: directory, then the cells, then the entities on an 8-byte boundary. */
static int emit_store(unsigned char **bytes, size_t *nbytes)
{
	unsigned char *cells = NULL;
	unsigned char *ents = NULL;
	unsigned char *out;
	size_t cells_n = 0;
	size_t ents_n = 0;
	size_t ent_off;
	size_t total;
	struct proto_store6_hdr hdr;
	struct proto_store6_section sec[2];

	if (emit_cells(&cells, &cells_n) != 0 || emit_entities(&ents, &ents_n) != 0) {
		free(cells);
		free(ents);
		return -1;
	}
	if (cells_n > SIZE_MAX - 64u || ents_n > SIZE_MAX - 64u - cells_n) {
		free(cells);
		free(ents);
		return -1;
	}
	ent_off = 64u + cells_n;
	ent_off = (ent_off + 7u) & ~(size_t)7u;
	if (ents_n > SIZE_MAX - ent_off) {
		free(cells);
		free(ents);
		return -1;
	}
	total = ent_off + ents_n;
	out = calloc(1, total);
	if (out == NULL) {
		free(cells);
		free(ents);
		return -1;
	}
	memset(&hdr, 0, sizeof hdr);
	memset(sec, 0, sizeof sec);
	hdr.magic = PROTO_STORE6_MAGIC;
	hdr.version = (uint16_t)PROTO_STORE6_VERSION;
	hdr.section_count = 2;
	sec[0].type = (uint16_t)PROTO_STORE6_CELLS;
	sec[0].offset = 64;
	sec[0].length = cells_n;
	sec[1].type = (uint16_t)PROTO_STORE6_ENTITIES;
	sec[1].offset = ent_off;
	sec[1].length = ents_n;
	memcpy(out, &hdr, sizeof hdr);
	memcpy(out + sizeof hdr, sec, sizeof sec);
	memcpy(out + 64, cells, cells_n);
	memcpy(out + ent_off, ents, ents_n);
	free(cells);
	free(ents);
	*bytes = out;
	*nbytes = total;
	return 0;
}

/* One STR6 image. *bytes is NULL when persist is off or nothing
 * has changed since the last copy. A failed build puts the dirty
 * flag back so the next tick retries the whole file.
 */
static int ruleset6_save(void *state, unsigned char **bytes, size_t *nbytes)
{
	int store;

	ruleset6_use(state);
	if (bytes == NULL || nbytes == NULL)
		return -1;
	*bytes = NULL;
	*nbytes = 0;
	if (!persist_on || rs6 == NULL)
		return 0;
	store = __atomic_exchange_n(&store_dirty, 0, __ATOMIC_RELAXED);
	if (!store)
		return 0;
	__atomic_store_n(&saved_rt, tls_rt, __ATOMIC_RELAXED);
	if (emit_store(bytes, nbytes) != 0) {
		store_touch();
		return -1;
	}
	return 0;
}

static int publish_loaded(struct ecs_world *w, void **state, uint64_t *nbytes)
{
	unsigned char *image;

	image = calloc(1, proto_map6_image_bytes(w->cell_count));
	if (image == NULL) {
		free_world(w);
		return -1;
	}
	ruleset6_bind(w);
	tick_blocked = 0;
	tick_latched = 0;
	contact_clear();
	shadow.have = 0;
	publish_force_full = 0;
	afford_rebuild(w);
	project(w, (struct proto_map6_chunk *)image);
	write_publish(w, (struct proto_map6_chunk *)image);
	if (world_remember(image, w) != 0) {
		free(image);
		free_world(w);
		return -1;
	}
	*state = image;
	*nbytes = proto_map6_image_bytes(w->cell_count);
	return 0;
}

static int build_world(const char *path, const unsigned char *map_bytes, size_t map_n,
		       const unsigned char *obj_bytes, size_t obj_n, struct ecs_world **out)
{
	struct proto_map6_chunk hdr;
	struct ecs_world *w;
	struct ruleset6_rt *rt;
	int bad_map;

	const struct proto_map6_cell *src;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t ci;

	bad_map = parse_map6(map_bytes, map_n, &hdr);
	if (bad_map != 0 ||
	    !grid_rect((const struct proto_map6_cell *)(map_bytes + sizeof hdr),
		       hdr.cell_count, &width, &height)) {
		map_note(path, bad_map != 0 ? "bad image" : "bad grid");
		return -1;
	}
	w = calloc(1, sizeof *w);
	if (w == NULL)
		return -1;
	rt = calloc(1, sizeof *rt);
	if (rt == NULL) {
		free(w);
		return -1;
	}
	ecs_init(w);
	w->rt = rt;
	ruleset6_bind(w);
	w->generation = hdr.generation;
	w->world_gen = hdr.world_gen;
	w->width = width;
	w->height = height;
	w->cell_count = width * height;
	src = (const struct proto_map6_cell *)(map_bytes + sizeof hdr);
	for (ci = 0; ci < hdr.cell_count; ci++) {
		uint32_t slot = (uint32_t)src[ci].y * width + (uint32_t)src[ci].x;

		w->cells[slot] = src[ci];
	}
	if (parse_obj6(w, obj_bytes, obj_n) != 0) {
		map_note(path, "bad image");
		free_world(w);
		return -1;
	}
	__atomic_store_n(&store_dirty, 0, __ATOMIC_RELAXED);
	*out = w;
	return 0;
}

static int ranges_overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
	if (an == 0 || bn == 0)
		return 0;
	if (a <= b)
		return a + an > b;
	return b + bn > a;
}

/* STR6 sections. Both required, each once, inside the file, 8-byte
 * aligned, and not overlapping. A byte outside the directory and
 * the two slices is zero.
 */
static int split_store(const unsigned char *file, size_t n,
		       const unsigned char **cells, size_t *cells_n,
		       const unsigned char **ents, size_t *ents_n)
{
	struct proto_store6_hdr hdr;
	struct proto_store6_section sec[2];
	uint64_t off[2];
	uint64_t len[2];
	size_t dir;
	size_t p;
	unsigned i;
	int seen_cells = 0;
	int seen_ents = 0;

	if (n < sizeof hdr)
		return -1;
	memcpy(&hdr, file, sizeof hdr);
	if (hdr.magic != PROTO_STORE6_MAGIC || hdr.version != PROTO_STORE6_VERSION)
		return -1;
	if (hdr.section_count != 2 || hdr.flags != 0 || hdr.reserved != 0)
		return -1;
	dir = sizeof hdr + sizeof sec;
	if (n < dir)
		return -1;
	memcpy(sec, file + sizeof hdr, sizeof sec);
	for (i = 0; i < 2u; i++) {
		if (sec[i].reserved0 != 0 || sec[i].reserved1 != 0)
			return -1;
		if ((sec[i].offset & 7u) != 0 || sec[i].offset < dir)
			return -1;
		if (sec[i].length > n || sec[i].offset > (uint64_t)n - sec[i].length)
			return -1;
		if (sec[i].type == (uint16_t)PROTO_STORE6_CELLS) {
			if (seen_cells)
				return -1;
			seen_cells = 1;
			*cells = file + (size_t)sec[i].offset;
			*cells_n = (size_t)sec[i].length;
		} else if (sec[i].type == (uint16_t)PROTO_STORE6_ENTITIES) {
			if (seen_ents)
				return -1;
			seen_ents = 1;
			*ents = file + (size_t)sec[i].offset;
			*ents_n = (size_t)sec[i].length;
		} else {
			return -1;
		}
		off[i] = sec[i].offset;
		len[i] = sec[i].length;
	}
	if (!seen_cells || !seen_ents)
		return -1;
	if (ranges_overlap(off[0], len[0], off[1], len[1]))
		return -1;
	for (p = dir; p < n; p++) {
		int inside = 0;

		for (i = 0; i < 2u; i++) {
			if ((uint64_t)p >= off[i] && (uint64_t)p < off[i] + len[i])
				inside = 1;
		}
		if (!inside && file[p] != 0)
			return -1;
	}
	return 0;
}

static int ruleset6_load(const char *path, void **state, uint64_t *nbytes)
{
	unsigned char *file = NULL;
	const unsigned char *cells;
	const unsigned char *ents;
	struct ecs_world *w = NULL;
	size_t file_n = 0;
	size_t cells_n = 0;
	size_t ents_n = 0;

	if (path == NULL || state == NULL || nbytes == NULL)
		return -1;
	*state = NULL;
	*nbytes = 0;
	if (read_file(path, &file, &file_n, 4) != 0)
		return -1;
	if (split_store(file, file_n, &cells, &cells_n, &ents, &ents_n) != 0) {
		map_note(path, "bad image");
		free(file);
		return -1;
	}
	if (build_world(path, cells, cells_n, ents, ents_n, &w) != 0) {
		free(file);
		return -1;
	}
	free(file);
	if (publish_loaded(w, state, nbytes) != 0)
		return -1;
	ruleset6_use(*state);
	return 0;
}

int ruleset6_load_mem(const unsigned char *bytes, size_t nbytes, void **state,
		      uint64_t *image_bytes)
{
	const unsigned char *cells;
	const unsigned char *ents;
	struct ecs_world *w = NULL;
	size_t cells_n = 0;
	size_t ents_n = 0;

	if (bytes == NULL || state == NULL || image_bytes == NULL)
		return -1;
	*state = NULL;
	*image_bytes = 0;
	if (split_store(bytes, nbytes, &cells, &cells_n, &ents, &ents_n) != 0)
		return -1;
	if (build_world(NULL, cells, cells_n, ents, ents_n, &w) != 0)
		return -1;
	if (publish_loaded(w, state, image_bytes) != 0)
		return -1;
	ruleset6_use(*state);
	return 0;
}

static void copy_text(char *dst, uint16_t *out_len, const char *src, uint16_t len)
{
	if (len > 32)
		len = 32;
	*out_len = len;
	if (len != 0 && src != NULL)
		memcpy(dst, src, len);
}

static void note_spawn_id(struct ecs_world *w, uint64_t id)
{
	if (id >= w->next_id && id < PROTO_PLAYER_OBJECT_BASE)
		w->next_id = id + 1u;
	note_issued(id);
}

void ruleset6_body_release(struct ruleset6_body *body)
{
	if (body == NULL)
		return;
	free(body->node);
	body->node = NULL;
	body->node_n = 0;
}

static void read_node(const struct ecs_world *w, uint32_t slot, struct ruleset6_node *n)
{
	memset(n, 0, sizeof *n);
	n->object_id = w->id[slot];
	if (w->mask[slot] & ECS_KIND)
		n->kind = w->kind[slot];
	if (w->mask[slot] & ECS_NAME)
		copy_text(n->name, &n->name_len, w->name[slot], w->name_len[slot]);
	if (w->mask[slot] & ECS_QTY) {
		n->has_qty = 1;
		n->qty = w->qty[slot];
	}
	if (w->mask[slot] & ECS_CAP) {
		n->has_cap = 1;
		n->cap = w->capv[slot];
	}
	if (w->mask[slot] & ECS_PLAYER)
		n->account = w->account[slot];
	n->actor_id = w->ident_actor[slot];
	n->caste_id = w->caste_id[slot];
	n->gm = w->gm[slot];
	n->health = w->health[slot];
	n->thirst = w->thirst[slot];
	n->hunger = w->hunger[slot];
	n->ident_kind = w->ident_kind[slot];
	n->ident_singleton = w->ident_singleton[slot];
	if ((w->mask[slot] & ECS_IDENTITY) != 0 && w->caste_len[slot] != 0)
		copy_text(n->caste, &n->caste_len, w->caste[slot], w->caste_len[slot]);
	n->agent_version = w->agent_version[slot];
	n->has_inv = (w->mask[slot] & ECS_INV) != 0;
}

static void node_onto_body(const struct ruleset6_node *n, struct ruleset6_body *b)
{
	b->object_id = n->object_id;
	b->account = n->account;
	b->actor_id = n->actor_id;
	b->kind = n->kind;
	b->caste_id = n->caste_id;
	b->gm = n->gm;
	b->health = n->health;
	b->thirst = n->thirst;
	b->hunger = n->hunger;
	b->ident_kind = n->ident_kind;
	b->ident_singleton = n->ident_singleton;
	b->has_inv = n->has_inv;
	b->has_qty = n->has_qty;
	b->has_cap = n->has_cap;
	b->name_len = n->name_len;
	b->caste_len = n->caste_len;
	memcpy(b->name, n->name, sizeof b->name);
	memcpy(b->caste, n->caste, sizeof b->caste);
	b->qty = n->qty;
	b->cap = n->cap;
	b->agent_version = n->agent_version;
}

static int seen_has(const uint64_t *seen, uint32_t n, uint64_t id)
{
	uint32_t i;

	for (i = 0; i < n; i++) {
		if (seen[i] == id)
			return 1;
	}
	return 0;
}

struct copy_job {
	uint32_t parent;
	uint32_t slot;
};

/* 0 when the pack was queued. -1 when the closure cannot grow. */
static int enqueue_children(const struct ecs_world *w, uint32_t slot, uint32_t parent,
			    struct copy_job *q, uint32_t *qt, uint32_t qh, uint32_t node_n,
			    uint64_t *seen, uint32_t *seen_n)
{
	uint64_t held[8];
	uint64_t self;
	uint32_t n;
	uint32_t i;

	if ((w->mask[slot] & ECS_INV) == 0)
		return 0;
	self = w->id[slot];
	n = w->inv_n[slot];
	if (n > 8)
		n = 8;
	for (i = 0; i < n; i++)
		held[i] = w->inv[slot][i];
	for (i = 0; i < n; i++) {
		uint32_t found;

		if (held[i] == 0 || held[i] == self || seen_has(seen, *seen_n, held[i]))
			continue;
		found = ecs_find(w, held[i]);
		if (found == ECS_NONE || found == slot)
			continue;
		if (node_n + (*qt - qh) >= ECS_MAX || *seen_n >= ECS_MAX)
			return -1;
		seen[(*seen_n)++] = held[i];
		q[*qt].parent = parent;
		q[*qt].slot = found;
		(*qt)++;
	}
	return 0;
}

/* Fills out from slot and every pack id reachable from it. An id
 * already taken is not followed, and the later parent does not list
 * it. Failure frees the pool and leaves the world unchanged.
 */
static int copy_closure(const struct ecs_world *w, uint32_t slot, struct ruleset6_body *out)
{
	struct copy_job q[ECS_MAX];
	uint64_t seen[ECS_MAX];
	struct ruleset6_node root;
	uint32_t qh = 0;
	uint32_t qt = 0;
	uint32_t seen_n = 0;

	if (out == NULL || slot >= ECS_MAX)
		return -1;
	ruleset6_body_release(out);
	memset(out, 0, sizeof *out);
	read_node(w, slot, &root);
	node_onto_body(&root, out);
	if (seen_n >= ECS_MAX) {
		ruleset6_body_release(out);
		memset(out, 0, sizeof *out);
		return -1;
	}
	seen[seen_n++] = out->object_id;
	if (enqueue_children(w, slot, UINT32_MAX, q, &qt, qh, 0, seen, &seen_n) != 0) {
		ruleset6_body_release(out);
		memset(out, 0, sizeof *out);
		return -1;
	}
	while (qh < qt) {
		struct copy_job job = q[qh++];
		struct ruleset6_node *grown;
		uint32_t index;

		if (out->node_n >= ECS_MAX) {
			ruleset6_body_release(out);
			memset(out, 0, sizeof *out);
			return -1;
		}
		grown = realloc(out->node, (size_t)(out->node_n + 1u) * sizeof *grown);
		if (grown == NULL) {
			ruleset6_body_release(out);
			memset(out, 0, sizeof *out);
			return -1;
		}
		out->node = grown;
		index = out->node_n;
		read_node(w, job.slot, &out->node[index]);
		out->node_n++;
		if (job.parent == UINT32_MAX) {
			if (out->inv_n >= 8) {
				ruleset6_body_release(out);
				memset(out, 0, sizeof *out);
				return -1;
			}
			out->child[out->inv_n++] = index;
		} else {
			struct ruleset6_node *parent = &out->node[job.parent];

			if (parent->child_n >= 8) {
				ruleset6_body_release(out);
				memset(out, 0, sizeof *out);
				return -1;
			}
			parent->child[parent->child_n++] = index;
		}
		if (enqueue_children(w, job.slot, index, q, &qt, qh, out->node_n, seen,
				     &seen_n) != 0) {
			ruleset6_body_release(out);
			memset(out, 0, sizeof *out);
			return -1;
		}
	}
	return 0;
}

static void discard_ids(struct ecs_world *w, const struct ruleset6_body *body)
{
	uint32_t i;

	if (body == NULL)
		return;
	if (body->node != NULL) {
		for (i = body->node_n; i > 0; i--) {
			uint32_t slot = ecs_find(w, body->node[i - 1u].object_id);

			if (slot != ECS_NONE)
				destroy_slot(w, slot);
		}
	}
	if (body->object_id != 0) {
		uint32_t slot = ecs_find(w, body->object_id);

		if (slot != ECS_NONE)
			destroy_slot(w, slot);
	}
}

static int apply_node(struct ecs_world *w, uint32_t slot, const struct ruleset6_node *n)
{
	if (n->account != 0 && ecs_set_player(w, slot, n->account) != 0)
		return -1;
	ecs_set_kind(w, slot, n->kind);
	if (n->name_len != 0)
		ecs_set_name(w, slot, n->name, n->name_len > 32 ? 32 : n->name_len);
	if (n->has_qty)
		ecs_set_qty(w, slot, n->qty);
	if (n->has_cap)
		ecs_set_cap(w, slot, n->cap);
	w->gm[slot] = n->gm;
	w->ident_actor[slot] = n->actor_id;
	w->caste_id[slot] = n->caste_id;
	w->health[slot] = n->health;
	w->thirst[slot] = n->thirst;
	w->hunger[slot] = n->hunger;
	w->ident_kind[slot] = n->ident_kind;
	w->ident_singleton[slot] = n->ident_singleton;
	if (n->caste_len != 0 && n->caste_len <= 32) {
		w->caste_len[slot] = n->caste_len;
		memcpy(w->caste[slot], n->caste, n->caste_len);
	}
	if (n->ident_kind != 0)
		w->mask[slot] |= ECS_VITALS | ECS_IDENTITY;
	w->agent_version[slot] = n->agent_version;
	if (n->has_inv)
		w->mask[slot] |= ECS_INV;
	return 0;
}

static int closure_ids_ok(const struct ecs_world *w, const struct ruleset6_body *in)
{
	uint32_t i;
	uint32_t j;

	if (in->object_id == 0 || in->inv_n > 8 || in->node_n > ECS_MAX)
		return 0;
	if (in->node_n > 0 && in->node == NULL)
		return 0;
	if (ecs_find(w, in->object_id) != ECS_NONE)
		return 0;
	for (i = 0; i < in->inv_n; i++) {
		if (in->child[i] >= in->node_n)
			return 0;
	}
	for (i = 0; i < in->node_n; i++) {
		const struct ruleset6_node *n = &in->node[i];

		if (n->object_id == 0 || n->object_id == in->object_id)
			return 0;
		if (ecs_find(w, n->object_id) != ECS_NONE)
			return 0;
		if (n->child_n > 8)
			return 0;
		for (j = 0; j < n->child_n; j++) {
			if (n->child[j] >= in->node_n)
				return 0;
		}
		for (j = 0; j < i; j++) {
			if (in->node[j].object_id == n->object_id)
				return 0;
		}
	}
	return 1;
}

static void body_as_node(const struct ruleset6_body *b, struct ruleset6_node *n)
{
	memset(n, 0, sizeof *n);
	n->object_id = b->object_id;
	n->account = b->account;
	n->actor_id = b->actor_id;
	n->kind = b->kind;
	n->caste_id = b->caste_id;
	n->qty = b->qty;
	n->cap = b->cap;
	n->gm = b->gm;
	n->health = b->health;
	n->thirst = b->thirst;
	n->hunger = b->hunger;
	n->ident_kind = b->ident_kind;
	n->ident_singleton = b->ident_singleton;
	n->has_inv = b->has_inv;
	n->has_qty = b->has_qty;
	n->has_cap = b->has_cap;
	n->name_len = b->name_len;
	n->caste_len = b->caste_len;
	memcpy(n->name, b->name, sizeof n->name);
	memcpy(n->caste, b->caste, sizeof n->caste);
	n->child_n = b->inv_n;
	memcpy(n->child, b->child, sizeof n->child);
	n->agent_version = b->agent_version;
}

/* Spawns the closure. place_root puts the root on (x, y). Children
 * stay in their parent's pack. A failure destroys what this call
 * spawned and leaves the pool for the caller.
 */
static int spawn_closure(struct ecs_world *w, const struct ruleset6_body *in, int place_root,
			 int32_t x, int32_t y, uint32_t *root_slot)
{
	struct ruleset6_node root;
	uint32_t *slots;
	uint32_t nslot = 0;
	uint32_t i;
	uint16_t code;
	uint32_t detail;

	if (w == NULL || in == NULL || !closure_ids_ok(w, in))
		return -1;
	if (place_root && !cell_enterable(w, ECS_NONE, x, y, &code, &detail))
		return -1;
	slots = calloc((size_t)in->node_n + 1u, sizeof *slots);
	if (slots == NULL)
		return -1;
	body_as_node(in, &root);
	slots[nslot] = ecs_spawn(w, in->object_id);
	if (slots[nslot] == ECS_NONE) {
		free(slots);
		return -1;
	}
	nslot++;
	for (i = 0; i < in->node_n; i++) {
		slots[nslot] = ecs_spawn(w, in->node[i].object_id);
		if (slots[nslot] == ECS_NONE) {
			uint32_t k;

			for (k = nslot; k > 0; k--)
				destroy_slot(w, slots[k - 1u]);
			free(slots);
			return -1;
		}
		nslot++;
	}
	if (apply_node(w, slots[0], &root) != 0) {
		uint32_t k;

		for (k = nslot; k > 0; k--)
			destroy_slot(w, slots[k - 1u]);
		free(slots);
		return -1;
	}
	for (i = 0; i < in->node_n; i++) {
		if (apply_node(w, slots[i + 1u], &in->node[i]) != 0) {
			uint32_t k;

			for (k = nslot; k > 0; k--)
				destroy_slot(w, slots[k - 1u]);
			free(slots);
			return -1;
		}
	}
	for (i = 0; i < in->inv_n; i++) {
		uint32_t idx = in->child[i];

		if (ecs_inv_add(w, slots[0], in->node[idx].object_id) != 0) {
			uint32_t k;

			for (k = nslot; k > 0; k--)
				destroy_slot(w, slots[k - 1u]);
			free(slots);
			return -1;
		}
	}
	for (i = 0; i < in->node_n; i++) {
		uint32_t c;

		for (c = 0; c < in->node[i].child_n; c++) {
			uint32_t idx = in->node[i].child[c];

			if (ecs_inv_add(w, slots[i + 1u], in->node[idx].object_id) != 0) {
				uint32_t k;

				for (k = nslot; k > 0; k--)
					destroy_slot(w, slots[k - 1u]);
				free(slots);
				return -1;
			}
		}
	}
	if (place_root)
		place(w, slots[0], x, y);
	note_spawn_id(w, in->object_id);
	for (i = 0; i < in->node_n; i++)
		note_spawn_id(w, in->node[i].object_id);
	if (root_slot != NULL)
		*root_slot = slots[0];
	free(slots);
	store_touch();
	return 0;
}

uint64_t ruleset6_cross_post(const struct ruleset6_body *body)
{
	if (body == NULL)
		return 0;
	if (body->account != 0 || (body->caste_id >= 1 && body->actor_id != 0))
		return body->agent_version + 1;
	return body->agent_version;
}

void ruleset6_cross_clear(void *state)
{
	ruleset6_use(state);
	if (rs6 == NULL)
		return;
	rs6->cross_actor = 0;
	rs6->cross_version = 0;
}

int ruleset6_detach(void *state, uint64_t object_id, struct ruleset6_body *out)
{
	struct ecs_world *w;
	uint32_t slot;

	ruleset6_use(state);
	if (rs6 == NULL || out == NULL || object_id == 0)
		return -1;
	w = rs6;
	slot = ecs_find(w, object_id);
	if (slot == ECS_NONE || (w->mask[slot] & ECS_POS) == 0)
		return -1;
	if (copy_closure(w, slot, out) != 0)
		return -1;
	w->cross_actor = out->actor_id;
	w->cross_version = ruleset6_cross_post(out);
	discard_ids(w, out);
	store_touch();
	return 0;
}

int ruleset6_attach(void *state, const struct ruleset6_body *in, int32_t x, int32_t y)
{
	ruleset6_use(state);
	if (rs6 == NULL || in == NULL)
		return -1;
	return spawn_closure(rs6, in, 1, x, y, NULL);
}

/* Copies the entity and its pack, then removes it. The pool stays
 * with the caller. A failed remove frees that pool and leaves the
 * entity where it was.
 */
static int take_closure(struct ecs_world *w, uint32_t holder, uint32_t held,
			struct ruleset6_body *item, int from_pack)
{
	if (item == NULL)
		return -1;
	if (copy_closure(w, held, item) != 0)
		return -1;
	if (from_pack && ecs_inv_remove(w, holder, item->object_id) != 0) {
		ruleset6_body_release(item);
		return -1;
	}
	discard_ids(w, item);
	store_touch();
	return 0;
}

static int cell_refused(struct ecs_world *w, struct proto_map6_chunk *chunk,
			const struct proto_action *slot, uint16_t code)
{
	finish_action(w, chunk, slot, code, 0);
	return -1;
}

int ruleset6_cell_auth(void *state, const struct proto_action *slot, int in_range,
		       struct ruleset6_body *item)
{
	struct proto_map6_chunk *chunk = state;
	struct ecs_world *w;
	uint32_t who;
	uint16_t action;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL)
		return -1;
	w = rs6;
	who = actor_body(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0)
		return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR);
	if (!in_range)
		return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
	action = slot->action_id;
	if (action == (uint16_t)PROTO_ACTION_DROP) {
		uint32_t held;

		if (paused || item == NULL)
			return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		held = ecs_find(w, slot->target_id);
		if (held == ECS_NONE || !item_kind(w, held) || !inv_has(w, who, slot->target_id))
			return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		if (take_closure(w, who, held, item, 1) != 0)
			return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		bump_agent(w, who);
		return 0;
	}
	if (action == (uint16_t)PROTO_ACTION_CREATE) {
		if (!actor_gm(w, who) || slot->target_id == 0 || slot->target_id > 0xffffffffull)
			return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		return 0;
	}
	if (action == (uint16_t)PROTO_ACTION_SPAWNUNIT) {
		uint16_t designation = 0;
		uint64_t owner = slot->reserved1;

		if (!actor_gm(w, who) || slot->target_id == 0 || slot->target_id > 2147483647ull ||
		    owner < PROTO_AGENT_ACTOR_BASE || owner >= PROTO_PLAYER_OBJECT_BASE ||
		    !token_designation(slot, &designation) || designation == 0)
			return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		return 0;
	}
	if (action == (uint16_t)PROTO_ACTION_KICK || action == (uint16_t)PROTO_ACTION_DESTROY ||
	    action == (uint16_t)PROTO_ACTION_DEATH || action == (uint16_t)PROTO_ACTION_SCAN ||
	    action == (uint16_t)PROTO_ACTION_MODIFY_TERRAIN) {
		if (!actor_gm(w, who))
			return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		return 0;
	}
	return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
}

static int cell_done(struct ecs_world *w, struct proto_map6_chunk *chunk,
		     const struct proto_action *slot, uint16_t code, uint32_t detail, int restore)
{
	finish_action(w, chunk, slot, code, detail);
	return restore ? -1 : 0;
}

static int cell_drop_place(struct ecs_world *w, struct proto_map6_chunk *chunk,
			   const struct proto_action *slot, const struct ruleset6_body *item)
{
	uint16_t code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
	uint32_t detail = 0;
	uint32_t occ[1];
	uint32_t spawned;

	if (item == NULL || item->object_id == 0)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0, 0);
	if (!cell_enterable(w, ECS_NONE, slot->x, slot->y, &code, &detail) ||
	    ecs_at(w, slot->x, slot->y, occ, 1) != 0)
		return cell_done(w, chunk, slot, code, detail, 1);
	if (spawn_closure(w, item, 1, slot->x, slot->y, &spawned) != 0)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0, 1);
	note_position(w, slot->actor_id, item->object_id, 0, 0, 0, slot->x, slot->y);
	note_inventory(w, slot->actor_id, item->object_id, 0, item_add(w, spawned),
		       item_add(w, spawned), "drop");
	return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0, 0);
}

static int cell_create_place(struct ecs_world *w, struct proto_map6_chunk *chunk,
			     const struct proto_action *slot)
{
	uint16_t code;
	uint32_t detail;
	uint32_t kind;
	uint64_t id;
	uint32_t spawned;

	if (!cell_enterable(w, ECS_NONE, slot->x, slot->y, &code, &detail))
		return cell_done(w, chunk, slot, code, detail, 0);
	kind = (uint32_t)slot->target_id;
	id = take_id();
	if (id == 0)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0, 0);
	spawned = ecs_spawn(w, id);
	if (spawned == ECS_NONE)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0, 0);
	place(w, spawned, slot->x, slot->y);
	ecs_set_kind(w, spawned, kind);
	if (kind == RULESET6_KIND_DEER) {
		ecs_set_name(w, spawned, "deer", 4);
		ecs_set_qty(w, spawned, 5);
		ecs_set_cap(w, spawned, 5);
	} else if (kind == RULESET6_KIND_HALL) {
		ecs_set_name(w, spawned, "hall", 4);
		ecs_set_qty(w, spawned, 0);
		ecs_set_cap(w, spawned, 100);
		w->mask[spawned] |= ECS_INV;
		w->inv_n[spawned] = 0;
	} else if (kind == RULESET6_KIND_BAG) {
		ecs_set_name(w, spawned, "bag", 3);
		ecs_set_qty(w, spawned, 0);
		ecs_set_cap(w, spawned, 100);
		w->mask[spawned] |= ECS_INV;
		w->inv_n[spawned] = 0;
	}
	store_touch();
	note_created(w, slot->actor_id, id, 0, "create");
	note_position(w, slot->actor_id, id, 0, 0, 0, slot->x, slot->y);
	return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0, 0);
}

static int cell_bear(struct ecs_world *w, struct proto_map6_chunk *chunk,
		     const struct proto_action *slot)
{
	uint32_t spawned;
	uint16_t code;
	uint16_t designation = 0;
	uint32_t detail;
	uint64_t id;
	uint64_t actor;
	uint64_t owner;

	owner = slot->reserved1;
	if (!token_designation(slot, &designation) || designation == 0)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0, 0);
	if (!cell_enterable(w, ECS_NONE, slot->x, slot->y, &code, &detail))
		return cell_done(w, chunk, slot, code, detail, 0);
	if (living_units(w, (uint32_t)slot->target_id) >= PROTO_ACTOR_CAP ||
	    positioned_players(w) + living_units(w, 0) >= afford_actor_limit)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0, 0);
	id = take_id();
	if (id == 0)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0, 0);
	actor = PROTO_UNIT_ACTOR_BASE + id;
	spawned = ecs_spawn(w, id);
	if (spawned == ECS_NONE)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL, 0, 0);
	place(w, spawned, slot->x, slot->y);
	ecs_set_kind(w, spawned, designation);
	w->health[spawned] = 100;
	w->thirst[spawned] = 0;
	w->hunger[spawned] = 0;
	w->ident_kind[spawned] = (uint8_t)PROTO_IDENTITY_AGENT;
	w->ident_actor[spawned] = actor;
	w->family_id[spawned] = 0;
	w->caste_id[spawned] = (uint32_t)slot->target_id;
	w->owner_account[spawned] = owner;
	w->mask[spawned] |= ECS_VITALS | ECS_IDENTITY;
	if (designation == (uint16_t)RULESET6_KIND_UNIT) {
		w->mask[spawned] |= ECS_INV;
		w->inv_n[spawned] = 0;
	}
	store_touch();
	note_life(w, (uint16_t)SIM_EVENT_BIRTH, actor, id, (uint32_t)slot->target_id, designation,
		  slot->x, slot->y, 0, 0, "birth", 0, 0, 0);
	return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0, 0);
}

static int cell_terrain_write(struct ecs_world *w, struct proto_map6_chunk *chunk,
			      const struct proto_action *slot)
{
	uint32_t terrain = (uint32_t)slot->target_id;

	if (slot->x >= 0 && slot->y >= 0 && w->width != 0 && (uint32_t)slot->x < w->width &&
	    (uint32_t)slot->y < w->height) {
		uint32_t idx = (uint32_t)slot->y * w->width + (uint32_t)slot->x;
		struct proto_map6_cell *cell = &w->cells[idx];

		if (idx < w->cell_count && cell->x == slot->x && cell->y == slot->y) {
			if (cell->terrain_id != terrain) {
				uint32_t old_terrain = cell->terrain_id;

				cell->terrain_id = terrain;
				cell->watermark = w->sim_tick;
				bump_world(w);
				store_touch();
				afford_touch();
				note_terrain(w, slot, old_terrain, terrain);
			}
			return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0, 0);
		}
	}
	return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0, 0);
}

static int cell_kick_one(struct ecs_world *w, struct proto_map6_chunk *chunk,
			 const struct proto_action *slot)
{
	uint32_t occ[4];
	uint32_t n;
	uint32_t i;
	uint32_t found = ECS_NONE;

	n = ecs_at(w, slot->x, slot->y, occ, 4);
	for (i = 0; i < n; i++) {
		if ((w->mask[occ[i]] & ECS_PLAYER) == 0)
			continue;
		if (found != ECS_NONE)
			return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0, 0);
		found = occ[i];
	}
	if (found == ECS_NONE)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0, 0);
	finish_account(w, chunk, slot, w->account[found], (uint16_t)PROTO_RESULT_OK);
	return 0;
}

static int cell_destroy_one(struct ecs_world *w, struct proto_map6_chunk *chunk,
			    const struct proto_action *slot)
{
	uint32_t occ[4];
	uint32_t n;
	uint32_t body;
	uint32_t kicks;

	n = ecs_at(w, slot->x, slot->y, occ, 4);
	if (n == 0)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0, 0);
	if (n != 1)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0, 0);
	body = occ[0];
	kicks = destroy_tree(w, body, slot->actor_id, "destroy", chunk, slot);
	store_touch();
	if (kicks == 0)
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
	else
		project(w, chunk);
	return 0;
}

static int cell_death_one(struct ecs_world *w, struct proto_map6_chunk *chunk,
			  const struct proto_action *slot)
{
	uint32_t occ[4];
	uint32_t n;
	uint32_t body;
	uint32_t kind;
	uint32_t corpse = 0;
	uint64_t dying;
	uint64_t id;
	int deer = 0;

	n = ecs_at(w, slot->x, slot->y, occ, 4);
	if (n == 0)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_TARGET, 0, 0);
	if (n != 1)
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0, 0);
	body = occ[0];
	kind = (w->mask[body] & ECS_KIND) ? w->kind[body] : 0;
	if (!corpse_kind(kind, &corpse, &deer))
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0, 0);
	id = w->id[body];
	dying = 0;
	if (mind_bound(w, body)) {
		dying = w->ident_actor[body];
		w->health[body] = 0;
	}
	note_life(w, (uint16_t)SIM_EVENT_DEATH, slot->actor_id, 0, 0, 0, slot->x, slot->y, deer, 5,
		  "death", id, dying, corpse);
	if (dying != 0) {
		w->mask[body] &= ~(ECS_VITALS | ECS_IDENTITY);
		w->ident_kind[body] = 0;
		w->ident_singleton[body] = 0;
		w->ident_actor[body] = 0;
		w->caste_len[body] = 0;
		w->family_id[body] = 0;
		w->caste_id[body] = 0;
		memset(w->caste[body], 0, 32);
	}
	ecs_set_kind(w, body, corpse);
	if (deer) {
		ecs_set_qty(w, body, 5);
		ecs_set_cap(w, body, 5);
	}
	store_touch();
	afford_touch();
	return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0, 0);
}

static int cell_scan_one(struct ecs_world *w, struct proto_map6_chunk *chunk,
			 const struct proto_action *slot)
{
	uint32_t occ[ECS_MAX];
	uint32_t n;
	uint32_t i;
	struct scan_w buf;
	char line[192];

	memset(&buf, 0, sizeof buf);
	n = ecs_at(w, slot->x, slot->y, occ, ECS_MAX);
	if (n == 0)
		snprintf(line, sizeof line, "scan %d %d empty", (int)slot->x, (int)slot->y);
	else
		snprintf(line, sizeof line, "scan %d %d", (int)slot->x, (int)slot->y);
	scan_line(&buf, line);
	scan_cell_line(w, slot->x, slot->y, line, sizeof line);
	scan_line(&buf, line);
	if (n == 0) {
		scan_finish(&buf, slot);
		return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0, 0);
	}
	for (i = 0; i < n; i++) {
		scan_identity(w, occ[i], line, sizeof line);
		scan_line(&buf, line);
	}
	for (i = 0; i < n; i++) {
		scan_props(w, occ[i], line, sizeof line);
		scan_line(&buf, line);
		scan_pack(w, occ[i], &buf);
	}
	scan_finish(&buf, slot);
	return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0, 0);
}

int ruleset6_cell_apply(void *state, const struct proto_action *slot,
			const struct ruleset6_body *item)
{
	struct proto_map6_chunk *chunk = state;
	struct ecs_world *w;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL)
		return 0;
	w = rs6;
	if (slot->action_id == (uint16_t)PROTO_ACTION_DROP)
		return cell_drop_place(w, chunk, slot, item);
	if (slot->action_id == (uint16_t)PROTO_ACTION_CREATE)
		return cell_create_place(w, chunk, slot);
	if (slot->action_id == (uint16_t)PROTO_ACTION_SPAWNUNIT)
		return cell_bear(w, chunk, slot);
	if (slot->action_id == (uint16_t)PROTO_ACTION_MODIFY_TERRAIN)
		return cell_terrain_write(w, chunk, slot);
	if (slot->action_id == (uint16_t)PROTO_ACTION_KICK)
		return cell_kick_one(w, chunk, slot);
	if (slot->action_id == (uint16_t)PROTO_ACTION_DESTROY)
		return cell_destroy_one(w, chunk, slot);
	if (slot->action_id == (uint16_t)PROTO_ACTION_DEATH)
		return cell_death_one(w, chunk, slot);
	if (slot->action_id == (uint16_t)PROTO_ACTION_SCAN)
		return cell_scan_one(w, chunk, slot);
	return cell_done(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0, 0);
}

int ruleset6_cell_restore(void *state, uint64_t actor_id, const struct ruleset6_body *item)
{
	struct ecs_world *w;
	uint32_t who;
	uint32_t slot;

	ruleset6_use(state);
	if (rs6 == NULL || item == NULL || item->object_id == 0)
		return -1;
	w = rs6;
	who = actor_body(w, actor_id);
	if (who == ECS_NONE)
		return -1;
	if (spawn_closure(w, item, 0, 0, 0, &slot) != 0)
		return -1;
	if (ecs_inv_add(w, who, item->object_id) != 0) {
		discard_ids(w, item);
		return -1;
	}
	store_touch();
	bump_agent(w, who);
	return 0;
}

void ruleset6_cell_deny(void *state, const struct proto_action *slot)
{
	struct proto_map6_chunk *chunk = state;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL)
		return;
	finish_action(rs6, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
}

static int entity_verb(uint16_t action)
{
	return action == (uint16_t)PROTO_ACTION_HARVEST ||
	       action == (uint16_t)PROTO_ACTION_DEPOSIT ||
	       action == (uint16_t)PROTO_ACTION_WITHDRAW ||
	       action == (uint16_t)PROTO_ACTION_PICKUP;
}

int ruleset6_entity_at(void *state, uint64_t object_id, int32_t *x, int32_t *y,
		       uint32_t *kind, uint64_t *holder)
{
	struct ecs_world *w;
	uint32_t slot;
	uint32_t who;

	ruleset6_use(state);
	if (rs6 == NULL || object_id == 0)
		return -1;
	w = rs6;
	slot = ecs_find(w, object_id);
	if (slot == ECS_NONE)
		return -1;
	if (kind != NULL)
		*kind = (w->mask[slot] & ECS_KIND) ? w->kind[slot] : 0;
	if ((w->mask[slot] & ECS_POS) != 0) {
		if (x != NULL)
			*x = w->x[slot];
		if (y != NULL)
			*y = w->y[slot];
		if (holder != NULL)
			*holder = 0;
		return 0;
	}
	who = holder_of(w, object_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0)
		return -1;
	if (x != NULL)
		*x = w->x[who];
	if (y != NULL)
		*y = w->y[who];
	if (holder != NULL)
		*holder = w->id[who];
	return 0;
}

int ruleset6_entity_auth(void *state, const struct proto_action *slot, int in_range,
			 struct ruleset6_body *item)
{
	struct proto_map6_chunk *chunk = state;
	struct ecs_world *w;
	uint32_t who;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL)
		return -1;
	w = rs6;
	who = actor_body(w, slot->actor_id);
	if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0)
		return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NO_ACTOR);
	if (!in_range || !entity_verb(slot->action_id))
		return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
	if (slot->action_id == (uint16_t)PROTO_ACTION_DEPOSIT) {
		uint32_t held;

		if (paused || item == NULL)
			return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		held = ecs_find(w, slot->target_id);
		if (held == ECS_NONE || !item_kind(w, held) || !inv_has(w, who, slot->target_id))
			return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		if (take_closure(w, who, held, item, 1) != 0)
			return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		bump_agent(w, who);
		return 0;
	}
	if (w->inv_n[who] >= ECS_INV_CAP)
		return cell_refused(w, chunk, slot, (uint16_t)PROTO_RESULT_FULL);
	return 0;
}

int ruleset6_entity_apply(void *state, const struct proto_action *slot,
			  struct ruleset6_body *item, int32_t *cell_x, int32_t *cell_y,
			  int32_t *undo_qty, uint64_t *holder, uint16_t *code)
{
	struct ecs_world *w;
	uint16_t action;

	ruleset6_use(state);
	if (code != NULL)
		*code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
	if (rs6 == NULL || slot == NULL || item == NULL)
		return -1;
	w = rs6;
	action = slot->action_id;
	if (action == (uint16_t)PROTO_ACTION_HARVEST) {
		uint32_t deer = ecs_find(w, slot->target_id);
		uint64_t id;

		if (deer == ECS_NONE || (w->mask[deer] & (ECS_POS | ECS_KIND | ECS_QTY)) !=
						(ECS_POS | ECS_KIND | ECS_QTY) ||
		    w->kind[deer] != RULESET6_KIND_DEER || w->qty[deer] <= 0)
			return -1;
		if (cell_x != NULL)
			*cell_x = w->x[deer];
		if (cell_y != NULL)
			*cell_y = w->y[deer];
		if (undo_qty != NULL)
			*undo_qty = w->qty[deer];
		w->qty[deer]--;
		id = take_id();
		if (id == 0) {
			w->qty[deer]++;
			if (code != NULL)
				*code = (uint16_t)PROTO_RESULT_FULL;
			return -1;
		}
		ruleset6_body_release(item);
		memset(item, 0, sizeof *item);
		item->object_id = id;
		item->kind = RULESET6_KIND_MEAT;
		item->has_qty = 1;
		item->qty = 1;
		item->has_cap = 1;
		item->cap = INT32_MIN;
		copy_text(item->name, &item->name_len, "meat", 4);
		store_touch();
		if (code != NULL)
			*code = (uint16_t)PROTO_RESULT_OK;
		return 0;
	}
	if (action == (uint16_t)PROTO_ACTION_DEPOSIT) {
		uint32_t hall;
		uint32_t spawned;

		if (holder == NULL || *holder == 0 || item->object_id == 0)
			return -1;
		hall = ecs_find(w, *holder);
		if (hall == ECS_NONE || (w->mask[hall] & ECS_KIND) == 0 ||
		    !deposit_container(w->kind[hall]) || w->inv_n[hall] >= ECS_INV_CAP) {
			if (code != NULL)
				*code = (uint16_t)PROTO_RESULT_FULL;
			return -1;
		}
		if (spawn_closure(w, item, 0, 0, 0, &spawned) != 0) {
			if (code != NULL)
				*code = (uint16_t)PROTO_RESULT_FULL;
			return -1;
		}
		if (ecs_inv_add(w, hall, item->object_id) != 0) {
			discard_ids(w, item);
			if (code != NULL)
				*code = (uint16_t)PROTO_RESULT_FULL;
			return -1;
		}
		store_touch();
		if (code != NULL)
			*code = (uint16_t)PROTO_RESULT_OK;
		return 0;
	}
	if (action == (uint16_t)PROTO_ACTION_WITHDRAW ||
	    action == (uint16_t)PROTO_ACTION_PICKUP) {
		uint32_t found = ecs_find(w, slot->target_id);
		uint32_t who = ECS_NONE;

		if (found == ECS_NONE)
			return -1;
		if (action == (uint16_t)PROTO_ACTION_PICKUP) {
			if ((w->mask[found] & ECS_POS) == 0 || !item_kind(w, found))
				return -1;
			if (cell_x != NULL)
				*cell_x = w->x[found];
			if (cell_y != NULL)
				*cell_y = w->y[found];
		} else {
			who = holder_of(w, slot->target_id);
			if (who == ECS_NONE || (w->mask[who] & ECS_POS) == 0)
				return -1;
			if (holder != NULL)
				*holder = w->id[who];
			if (cell_x != NULL)
				*cell_x = w->x[who];
			if (cell_y != NULL)
				*cell_y = w->y[who];
		}
		if (take_closure(w, who, found, item,
				 action == (uint16_t)PROTO_ACTION_WITHDRAW) != 0)
			return -1;
		if (code != NULL)
			*code = (uint16_t)PROTO_RESULT_OK;
		return 0;
	}
	return -1;
}

int ruleset6_entity_finish(void *state, const struct proto_action *slot,
			   const struct ruleset6_body *item)
{
	struct proto_map6_chunk *chunk = state;
	struct ecs_world *w;
	uint32_t who;
	uint32_t spawned;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL)
		return -1;
	w = rs6;
	who = actor_body(w, slot->actor_id);
	if (who == ECS_NONE)
		return -1;
	if (slot->action_id == (uint16_t)PROTO_ACTION_DEPOSIT) {
		finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
		return 0;
	}
	if (item == NULL || spawn_closure(w, item, 0, 0, 0, &spawned) != 0)
		return -1;
	if (ecs_inv_add(w, who, item->object_id) != 0) {
		discard_ids(w, item);
		return -1;
	}
	store_touch();
	bump_agent(w, who);
	finish_action(w, chunk, slot, (uint16_t)PROTO_RESULT_OK, 0);
	return 0;
}

int ruleset6_entity_restore(void *state, const struct proto_action *slot,
			    const struct ruleset6_body *item, int32_t cell_x, int32_t cell_y,
			    int32_t undo_qty, uint64_t holder)
{
	struct ecs_world *w;
	uint32_t who;
	uint32_t spawned;

	ruleset6_use(state);
	if (rs6 == NULL || slot == NULL)
		return -1;
	w = rs6;
	if (slot->action_id == (uint16_t)PROTO_ACTION_DEPOSIT) {
		uint32_t root;
		uint32_t holder_slot;

		if (item == NULL || item->object_id == 0)
			return -1;
		/* The hall still lists the root. Children live in the bag,
		 * which discard removes with the root.
		 */
		root = ecs_find(w, item->object_id);
		if (root != ECS_NONE) {
			holder_slot = holder_of(w, item->object_id);
			if (holder_slot != ECS_NONE)
				ecs_inv_remove(w, holder_slot, item->object_id);
		}
		discard_ids(w, item);
		store_touch();
		if (actor_body(w, slot->actor_id) == ECS_NONE)
			return 1;
		return ruleset6_cell_restore(state, slot->actor_id, item);
	}
	if (slot->action_id == (uint16_t)PROTO_ACTION_HARVEST) {
		uint32_t deer = ecs_find(w, slot->target_id);

		if (deer == ECS_NONE) {
			deer = ecs_spawn(w, slot->target_id);
			if (deer == ECS_NONE)
				return -1;
			place(w, deer, cell_x, cell_y);
			ecs_set_kind(w, deer, RULESET6_KIND_DEER);
			ecs_set_name(w, deer, "deer", 4);
			note_spawn_id(w, slot->target_id);
		}
		ecs_set_qty(w, deer, undo_qty);
		store_touch();
		return 0;
	}
	if (item == NULL)
		return -1;
	if (slot->action_id == (uint16_t)PROTO_ACTION_PICKUP) {
		if (spawn_closure(w, item, 1, cell_x, cell_y, &spawned) != 0)
			return -1;
		return 0;
	}
	who = ecs_find(w, holder);
	if (who == ECS_NONE)
		return -1;
	if (spawn_closure(w, item, 0, 0, 0, &spawned) != 0)
		return -1;
	if (ecs_inv_add(w, who, item->object_id) != 0) {
		discard_ids(w, item);
		return -1;
	}
	store_touch();
	return 0;
}

void ruleset6_entity_deny(void *state, const struct proto_action *slot, uint16_t code)
{
	struct proto_map6_chunk *chunk = state;

	ruleset6_use(state);
	if (rs6 == NULL || chunk == NULL || slot == NULL)
		return;
	finish_action(rs6, chunk, slot, code, 0);
}

void ruleset6_entity_reap(void *state, const struct proto_action *slot)
{
	struct ecs_world *w;
	uint32_t deer;

	ruleset6_use(state);
	if (rs6 == NULL || slot == NULL || slot->action_id != (uint16_t)PROTO_ACTION_HARVEST)
		return;
	w = rs6;
	deer = ecs_find(w, slot->target_id);
	if (deer == ECS_NONE || (w->mask[deer] & ECS_QTY) == 0 || w->qty[deer] > 0)
		return;
	destroy_tree(w, deer, slot->actor_id, "harvest", NULL, NULL);
	store_touch();
}

int ruleset6_entity_ids(void *state, uint64_t *ids, uint32_t cap, uint32_t *n)
{
	struct ecs_world *w;
	uint32_t i;

	if (n == NULL)
		return -1;
	*n = 0;
	ruleset6_use(state);
	if (rs6 == NULL || ids == NULL)
		return -1;
	w = rs6;
	if (w->n > cap)
		return -1;
	for (i = 0; i < w->n; i++)
		ids[i] = w->id[w->dense[i]];
	*n = w->n;
	return 0;
}

void ruleset6_face_actors(void *state, uint32_t count[4])
{
	struct ecs_world *w;
	uint32_t i;
	uint32_t side;

	if (count == NULL)
		return;
	count[0] = 0;
	count[1] = 0;
	count[2] = 0;
	count[3] = 0;
	ruleset6_use(state);
	if (rs6 == NULL)
		return;
	w = rs6;
	side = w->width;
	if (side == 0)
		return;
	for (i = 0; i < w->n; i++) {
		uint32_t slot = w->dense[i];
		int32_t x;
		int32_t y;

		if (w->ident_actor[slot] == 0)
			continue;
		if ((w->mask[slot] & ECS_POS) == 0)
			continue;
		x = w->x[slot];
		y = w->y[slot];
		if (y == (int32_t)side - 1)
			count[0]++;
		if (x == (int32_t)side - 1)
			count[1]++;
		if (y == 0)
			count[2]++;
		if (x == 0)
			count[3]++;
	}
}

void ruleset6_set_log(ruleset6_log_fn fn)
{
	log_fn = fn;
}

void ruleset6_set_note(ruleset6_note_fn fn)
{
	note_fn = fn;
}

void ruleset6_set_trace(int on)
{
	trace_config = on ? 1 : 0;
}

void ruleset6_note_crossed(void *state, const struct proto_action *slot)
{
	ruleset6_use(state);
	if (rs6 == NULL || slot == NULL)
		return;
	push_result(rs6, slot, (uint16_t)PROTO_RESULT_OK, 0);
	note_command(rs6, slot, (uint16_t)PROTO_RESULT_OK);
	ruleset6_cross_clear(state);
}

void ruleset6_clock(uint64_t *tick, uint64_t *gen, uint64_t *world)
{
	if (tick == NULL || gen == NULL)
		return;
	if (rs6 == NULL) {
		*tick = 0;
		*gen = 0;
		if (world != NULL)
			*world = 0;
		return;
	}
	*tick = rs6->sim_tick;
	*gen = rs6->generation;
	if (world != NULL)
		*world = rs6->world_version;
}

void ruleset6_request_full(void)
{
	if (tls_rt == NULL)
		return;
	publish_force_full = 1;
}


static int ruleset6_legal(const struct proto_map_chunk *image, uint64_t observer_id,
			  uint16_t *ids, uint32_t *count)
{
	return ruleset6_legal_map((const struct proto_map6_chunk *)image, observer_id, ids,
				  count);
}

/* Coarse paint is 10 by 10. Each cell covers a 20 by 20 block.
 * 0 is unpainted. NULL paint is the noise sprinkle.
 */
#define RULESET6_COARSE 10u
#define RULESET6_BLOCK 20u
#define RULESET6_PAINT 100u

static uint64_t gen_mix(uint64_t x)
{
	x ^= x >> 30;
	x *= 0xbf58476d1ce4e5b9ULL;
	x ^= x >> 27;
	x *= 0x94d049bb133111ebULL;
	x ^= x >> 31;
	return x;
}

static int gen_terrain(uint8_t t)
{
	return t >= PROTO_TERRAIN_WATER && t <= PROTO_TERRAIN_MOUNTAIN;
}

static uint8_t gen_pick(uint64_t seed, uint32_t leaf, uint32_t cx, uint32_t cy)
{
	static const uint8_t pick[3] = {
		PROTO_TERRAIN_WATER, PROTO_TERRAIN_PLAINS, PROTO_TERRAIN_FOREST
	};
	uint64_t h;

	h = gen_mix(seed ^ (0x9E3779B97F4A7C15ULL * ((uint64_t)leaf + 1u)) ^
		    ((uint64_t)cx << 32) ^ cy);
	return pick[h % 3u];
}

static void gen_blocks(uint8_t *g, const uint8_t coarse[RULESET6_COARSE][RULESET6_COARSE],
		       uint64_t seed, uint32_t leaf)
{
	uint32_t cy;
	uint32_t cx;

	for (cy = 0; cy < RULESET6_COARSE; cy++) {
		for (cx = 0; cx < RULESET6_COARSE; cx++) {
			uint8_t base = coarse[cy][cx];
			uint64_t h = gen_mix(seed ^ (0x100000001B3ULL * ((uint64_t)leaf + 1u)) ^
					     ((uint64_t)cx << 40) ^ ((uint64_t)cy << 16));
			int c1x = (int)(h % RULESET6_BLOCK);
			int c1y = (int)((h >> 8) % RULESET6_BLOCK);
			int c2x = (int)((h >> 16) % RULESET6_BLOCK);
			int c2y = (int)((h >> 24) % RULESET6_BLOCK);
			uint32_t y;
			uint32_t x;

			for (y = 0; y < RULESET6_BLOCK; y++) {
				for (x = 0; x < RULESET6_BLOCK; x++) {
					uint8_t t = base;
					int dx1 = (int)x - c1x;
					int dy1 = (int)y - c1y;
					int dx2 = (int)x - c2x;
					int dy2 = (int)y - c2y;
					int clump = dx1 * dx1 + dy1 * dy1 <= 9 ||
						    dx2 * dx2 + dy2 * dy2 <= 9;

					if (base == PROTO_TERRAIN_FOREST && clump)
						t = PROTO_TERRAIN_PLAINS;
					else if (base == PROTO_TERRAIN_PLAINS && clump)
						t = PROTO_TERRAIN_FOREST;
					g[(cy * RULESET6_BLOCK + y) * RULESET6_SIDE +
					  (cx * RULESET6_BLOCK + x)] = t;
				}
			}
		}
	}
}

static void gen_inset_mountains(uint8_t *g,
				const uint8_t coarse[RULESET6_COARSE][RULESET6_COARSE])
{
	uint32_t cy;
	uint32_t cx;

	for (cy = 0; cy < RULESET6_COARSE; cy++) {
		for (cx = 0; cx < RULESET6_COARSE; cx++) {
			uint32_t y;
			uint32_t x;

			if (coarse[cy][cx] != PROTO_TERRAIN_MOUNTAIN)
				continue;
			for (y = 0; y < RULESET6_BLOCK; y++) {
				for (x = 0; x < RULESET6_BLOCK; x++) {
					if (x < 2u || y < 2u || x >= RULESET6_BLOCK - 2u ||
					    y >= RULESET6_BLOCK - 2u)
						g[(cy * RULESET6_BLOCK + y) * RULESET6_SIDE +
						  (cx * RULESET6_BLOCK + x)] = PROTO_TERRAIN_PLAINS;
				}
			}
		}
	}
}

/* Terrain at (x, y). Inside the leaf, the cell. On a cardinal
 * strip just outside, the block type of that edge. -1 when the
 * side was not given, or when the cell is a diagonal corner.
 * A block type covers the twenty outside cells of that block.
 */
static int gen_at(const uint8_t *g, int x, int y, const uint8_t *north, const uint8_t *east,
		  const uint8_t *south, const uint8_t *west)
{
	if (x >= 0 && y >= 0 && x < (int)RULESET6_SIDE && y < (int)RULESET6_SIDE)
		return g[(uint32_t)y * RULESET6_SIDE + (uint32_t)x];
	if (y >= (int)RULESET6_SIDE && y < (int)RULESET6_SIDE + (int)RULESET6_BLOCK && x >= 0 &&
	    x < (int)RULESET6_SIDE) {
		if (north == NULL)
			return -1;
		return north[(uint32_t)x / RULESET6_BLOCK];
	}
	if (y < 0 && y >= -(int)RULESET6_BLOCK && x >= 0 && x < (int)RULESET6_SIDE) {
		if (south == NULL)
			return -1;
		return south[(uint32_t)x / RULESET6_BLOCK];
	}
	if (x >= (int)RULESET6_SIDE && x < (int)RULESET6_SIDE + (int)RULESET6_BLOCK && y >= 0 &&
	    y < (int)RULESET6_SIDE) {
		if (east == NULL)
			return -1;
		return east[(uint32_t)y / RULESET6_BLOCK];
	}
	if (x < 0 && x >= -(int)RULESET6_BLOCK && y >= 0 && y < (int)RULESET6_SIDE) {
		if (west == NULL)
			return -1;
		return west[(uint32_t)y / RULESET6_BLOCK];
	}
	return -1;
}

/* Distance to a cell that is not water. 0 when none lies within maxd.
 * An absent outside cell is not land.
 */
static int gen_shore_dist(const uint8_t *src, int x, int y, int maxd, const uint8_t *north,
			  const uint8_t *east, const uint8_t *south, const uint8_t *west)
{
	int best = 0;
	int dy;

	for (dy = -maxd; dy <= maxd; dy++) {
		int dx;

		for (dx = -maxd; dx <= maxd; dx++) {
			int nx = x + dx;
			int ny = y + dy;
			int man = dx < 0 ? -dx : dx;
			int t;

			man += dy < 0 ? -dy : dy;
			if (man == 0 || man > maxd)
				continue;
			t = gen_at(src, nx, ny, north, east, south, west);
			if (t < 0 || t == PROTO_TERRAIN_WATER)
				continue;
			if (best == 0 || man < best)
				best = man;
		}
	}
	return best;
}

/* The band sits inside the water. Movement is cardinal, so the corner
 * where two water blocks meet has to be coast or the step cannot pass.
 */
static int gen_coast(uint8_t *g, const uint8_t *north, const uint8_t *east, const uint8_t *south,
		     const uint8_t *west)
{
	uint8_t *src = malloc((size_t)RULESET6_SIDE * RULESET6_SIDE);
	uint32_t y;

	if (src == NULL)
		return -1;
	memcpy(src, g, (size_t)RULESET6_SIDE * RULESET6_SIDE);
	for (y = 0; y < RULESET6_SIDE; y++) {
		uint32_t x;

		for (x = 0; x < RULESET6_SIDE; x++) {
			if (src[y * RULESET6_SIDE + x] != PROTO_TERRAIN_WATER)
				continue;
			if (gen_shore_dist(src, (int)x, (int)y, 2, north, east, south, west) == 0)
				continue;
			g[y * RULESET6_SIDE + x] = PROTO_TERRAIN_COAST;
		}
	}
	free(src);
	return 0;
}

static int gen_majority(uint8_t *g)
{
	uint8_t *src = malloc((size_t)RULESET6_SIDE * RULESET6_SIDE);
	uint32_t y;

	if (src == NULL)
		return -1;
	memcpy(src, g, (size_t)RULESET6_SIDE * RULESET6_SIDE);
	for (y = 1; y < RULESET6_SIDE - 1u; y++) {
		uint32_t x;

		for (x = 1; x < RULESET6_SIDE - 1u; x++) {
			uint8_t n = src[(y - 1u) * RULESET6_SIDE + x];
			uint8_t s = src[(y + 1u) * RULESET6_SIDE + x];
			uint8_t w = src[y * RULESET6_SIDE + (x - 1u)];
			uint8_t e = src[y * RULESET6_SIDE + (x + 1u)];

			if (n == s && s == w && w == e && n != src[y * RULESET6_SIDE + x])
				g[y * RULESET6_SIDE + x] = n;
		}
	}
	free(src);
	return 0;
}

/* Majority can put water back against land. The water cell becomes
 * coast. A mountain left against water becomes plains.
 */
static int gen_repair_shore(uint8_t *g, const uint8_t *north, const uint8_t *east,
			    const uint8_t *south, const uint8_t *west)
{
	uint8_t *src = malloc((size_t)RULESET6_SIDE * RULESET6_SIDE);
	uint32_t y;
	static const int dxs[4] = { 0, 0, -1, 1 };
	static const int dys[4] = { -1, 1, 0, 0 };

	if (src == NULL)
		return -1;
	memcpy(src, g, (size_t)RULESET6_SIDE * RULESET6_SIDE);
	for (y = 0; y < RULESET6_SIDE; y++) {
		uint32_t x;

		for (x = 0; x < RULESET6_SIDE; x++) {
			uint8_t t = src[y * RULESET6_SIDE + x];
			int water = 0;
			int land = 0;
			int i;

			for (i = 0; i < 4; i++) {
				int nb = gen_at(src, (int)x + dxs[i], (int)y + dys[i], north, east,
						south, west);

				if (nb < 0)
					continue;
				if (nb == PROTO_TERRAIN_WATER)
					water = 1;
				else if (nb == PROTO_TERRAIN_PLAINS || nb == PROTO_TERRAIN_FOREST ||
					 nb == PROTO_TERRAIN_MOUNTAIN)
					land = 1;
			}
			if (t == PROTO_TERRAIN_WATER && land)
				g[y * RULESET6_SIDE + x] = PROTO_TERRAIN_COAST;
			else if (t == PROTO_TERRAIN_MOUNTAIN && water)
				g[y * RULESET6_SIDE + x] = PROTO_TERRAIN_PLAINS;
		}
	}
	free(src);
	return 0;
}

/* Ten block types, or NULL. A NULL side has no outside cells.
 */
static int gen_border(const uint8_t *edge)
{
	uint32_t i;

	if (edge == NULL)
		return 0;
	for (i = 0; i < RULESET6_COARSE; i++) {
		if (!gen_terrain(edge[i]))
			return -1;
	}
	return 0;
}

static int gen_store(const uint8_t *g, uint64_t seed, unsigned char **bytes, size_t *nbytes)
{
	size_t cells_n = sizeof(struct proto_map6_chunk) +
			 (size_t)RULESET6_SIDE * RULESET6_SIDE * sizeof(struct proto_map6_cell);
	size_t ents_n = sizeof(struct proto_obj6_chunk);
	size_t ent_off;
	size_t total;
	unsigned char *out;
	struct proto_map6_chunk hdr;
	struct proto_obj6_chunk obj;
	struct proto_store6_hdr sh;
	struct proto_store6_section sec[2];
	uint32_t i;

	ent_off = 64u + cells_n;
	ent_off = (ent_off + 7u) & ~(size_t)7u;
	total = ent_off + ents_n;
	out = calloc(1, total);
	if (out == NULL)
		return -1;
	memset(&hdr, 0, sizeof hdr);
	hdr.magic = PROTO_MAP6_MAGIC;
	hdr.version = (uint16_t)PROTO_MAP6_VERSION;
	hdr.generation = 1;
	hdr.world_gen = seed;
	hdr.cell_count = RULESET6_SIDE * RULESET6_SIDE;
	memcpy(out + 64, &hdr, sizeof hdr);
	for (i = 0; i < RULESET6_SIDE * RULESET6_SIDE; i++) {
		struct proto_map6_cell cell;

		memset(&cell, 0, sizeof cell);
		cell.x = (int32_t)(i % RULESET6_SIDE);
		cell.y = (int32_t)(i / RULESET6_SIDE);
		cell.terrain_id = g[i];
		memcpy(out + 64 + sizeof hdr + (size_t)i * sizeof cell, &cell, sizeof cell);
	}
	memset(&obj, 0, sizeof obj);
	obj.magic = PROTO_OBJ6_MAGIC;
	obj.version = (uint16_t)PROTO_OBJ6_VERSION;
	obj.generation = 1;
	memcpy(out + ent_off, &obj, sizeof obj);
	memset(&sh, 0, sizeof sh);
	memset(sec, 0, sizeof sec);
	sh.magic = PROTO_STORE6_MAGIC;
	sh.version = (uint16_t)PROTO_STORE6_VERSION;
	sh.section_count = 2;
	sec[0].type = (uint16_t)PROTO_STORE6_CELLS;
	sec[0].offset = 64;
	sec[0].length = cells_n;
	sec[1].type = (uint16_t)PROTO_STORE6_ENTITIES;
	sec[1].offset = ent_off;
	sec[1].length = ents_n;
	memcpy(out, &sh, sizeof sh);
	memcpy(out + sizeof sh, sec, sizeof sec);
	*bytes = out;
	*nbytes = total;
	return 0;
}

static int ruleset6_generate(uint64_t seed, uint32_t leaf_index, const uint8_t *paint,
			     const uint8_t *north, const uint8_t *east, const uint8_t *south,
			     const uint8_t *west, unsigned char **bytes, size_t *nbytes)
{
	uint8_t coarse[RULESET6_COARSE][RULESET6_COARSE];
	uint8_t *g;
	uint32_t i;
	int rc;

	if (bytes == NULL || nbytes == NULL)
		return -1;
	*bytes = NULL;
	*nbytes = 0;
	if (gen_border(north) != 0 || gen_border(east) != 0 || gen_border(south) != 0 ||
	    gen_border(west) != 0)
		return -1;
	if (paint == NULL) {
		if (north != NULL || east != NULL || south != NULL || west != NULL)
			return -1;
	} else {
		for (i = 0; i < RULESET6_PAINT; i++) {
			if (paint[i] != 0 && !gen_terrain(paint[i]))
				return -1;
		}
	}
	g = calloc(1, (size_t)RULESET6_SIDE * RULESET6_SIDE);
	if (g == NULL)
		return -1;
	if (paint == NULL) {
		for (i = 0; i < RULESET6_SIDE * RULESET6_SIDE; i++) {
			uint32_t x = i % RULESET6_SIDE;
			uint32_t y = i / RULESET6_SIDE;
			uint64_t h = gen_mix(seed ^ (0x51ED270B17DE7EE5ULL * ((uint64_t)leaf_index + 1u)) ^
					     ((uint64_t)x << 32) ^ y);

			g[i] = (uint8_t)(h % 5u) + 1u;
		}
	} else {
		uint32_t cy;
		uint32_t cx;

		for (cy = 0; cy < RULESET6_COARSE; cy++) {
			for (cx = 0; cx < RULESET6_COARSE; cx++) {
				uint8_t t = paint[cy * RULESET6_COARSE + cx];

				coarse[cy][cx] = t == 0 ? gen_pick(seed, leaf_index, cx, cy) : t;
			}
		}
		gen_blocks(g, coarse, seed, leaf_index);
		gen_inset_mountains(g, coarse);
		if (gen_coast(g, north, east, south, west) != 0 || gen_majority(g) != 0 ||
		    gen_repair_shore(g, north, east, south, west) != 0) {
			free(g);
			return -1;
		}
	}
	rc = gen_store(g, seed, bytes, nbytes);
	free(g);
	return rc;
}

static const struct sim_ruleset ruleset6_export = {
	SIM_RULESET_VERSION,
	"ruleset6",
	ruleset6_load,
	ruleset6_apply,
	ruleset6_legal,
	ruleset6_set_persist,
	ruleset6_save,
	ruleset6_save_result,
	ruleset6_generate
};

#ifdef RULESET6_TEST
int ruleset6_test_release(void *image, uint64_t actor)
{
	uint32_t slot;

	if (rs6 == NULL || image == NULL)
		return -1;
	slot = ecs_find(rs6, PROTO_PLAYER_OBJECT_BASE + actor);
	if (slot == ECS_NONE)
		return -1;
	release_actor(rs6, actor);
	project(rs6, image);
	return ecs_find(rs6, PROTO_PLAYER_OBJECT_BASE + actor) == slot ? 0 : -1;
}

int ruleset6_test_set_qty(uint64_t object_id, int32_t qty)
{
	uint32_t slot;

	if (rs6 == NULL)
		return -1;
	slot = ecs_find(rs6, object_id);
	if (slot == ECS_NONE || (rs6->mask[slot] & ECS_QTY) == 0)
		return -1;
	rs6->qty[slot] = qty;
	afford_touch();
	return 0;
}

int ruleset6_test_give(uint64_t account, uint32_t kind, const char *name, uint16_t name_len,
		       int32_t qty, uint64_t *out_id)
{
	uint32_t who;
	uint32_t item;
	uint64_t id;

	if (rs6 == NULL || out_id == NULL || name_len > PROTO_MAP6_NAME_MAX)
		return -1;
	if (name_len != 0 && name == NULL)
		return -1;
	who = player_slot(rs6, account);
	if (who == ECS_NONE || rs6->inv_n[who] >= ECS_INV_CAP)
		return -1;
	id = take_id();
	if (id == 0)
		return -1;
	item = ecs_spawn(rs6, id);
	if (item == ECS_NONE)
		return -1;
	ecs_set_kind(rs6, item, kind);
	ecs_set_name(rs6, item, name, name_len);
	ecs_set_qty(rs6, item, qty);
	ecs_clear_pos(rs6, item);
	if (ecs_inv_add(rs6, who, id) != 0) {
		destroy_slot(rs6, item);
		return -1;
	}
	store_touch();
	afford_touch();
	*out_id = id;
	return 0;
}

int ruleset6_test_owner(uint64_t object_id, uint64_t *out)
{
	uint32_t slot;

	if (rs6 == NULL || out == NULL)
		return -1;
	slot = ecs_find(rs6, object_id);
	if (slot == ECS_NONE)
		return -1;
	*out = rs6->owner_account[slot];
	return 0;
}

int ruleset6_test_result_n(uint32_t *out)
{
	if (rs6 == NULL || out == NULL)
		return -1;
	*out = rs6->result_n;
	return 0;
}

int ruleset6_test_world(uint64_t *out)
{
	if (rs6 == NULL || out == NULL)
		return -1;
	*out = rs6->world_version;
	return 0;
}

int ruleset6_test_stock(uint64_t object_id, int count)
{
	int i;

	if (rs6 == NULL || count < 0)
		return -1;
	for (i = 0; i < count; i++) {
		uint32_t who;
		uint32_t item;
		uint64_t id;

		who = ecs_find(rs6, object_id);
		if (who == ECS_NONE || rs6->inv_n[who] >= ECS_INV_CAP)
			return -1;
		id = take_id();
		if (id == 0)
			return -1;
		item = ecs_spawn(rs6, id);
		if (item == ECS_NONE)
			return -1;
		ecs_set_kind(rs6, item, RULESET6_KIND_MEAT);
		ecs_set_qty(rs6, item, 1);
		ecs_clear_pos(rs6, item);
		if (ecs_inv_add(rs6, who, id) != 0)
			return -1;
	}
	return 0;
}

int ruleset6_test_unit(int32_t x, int32_t y, uint32_t caste, uint64_t *out_id)
{
	uint32_t slot;
	uint64_t id;

	if (rs6 == NULL || out_id == NULL || caste == 0)
		return -1;
	id = take_id();
	if (id == 0)
		return -1;
	slot = ecs_spawn(rs6, id);
	if (slot == ECS_NONE)
		return -1;
	place(rs6, slot, x, y);
	ecs_set_kind(rs6, slot, RULESET6_KIND_UNIT);
	rs6->caste_id[slot] = caste;
	rs6->ident_kind[slot] = (uint8_t)PROTO_IDENTITY_AGENT;
	rs6->ident_actor[slot] = PROTO_UNIT_ACTOR_BASE + id;
	rs6->health[slot] = 100;
	rs6->owner_account[slot] = 0;
	rs6->mask[slot] |= ECS_VITALS | ECS_IDENTITY;
	*out_id = id;
	return 0;
}

int ruleset6_test_place(uint32_t kind, const char *name, uint16_t name_len, int32_t x, int32_t y,
			int32_t qty, int32_t cap, uint64_t *out_id)
{
	uint32_t slot;
	uint64_t id;

	if (rs6 == NULL || out_id == NULL || name_len > PROTO_MAP6_NAME_MAX)
		return -1;
	if (name_len != 0 && name == NULL)
		return -1;
	id = take_id();
	if (id == 0)
		return -1;
	slot = ecs_spawn(rs6, id);
	if (slot == ECS_NONE)
		return -1;
	place(rs6, slot, x, y);
	ecs_set_kind(rs6, slot, kind);
	ecs_set_name(rs6, slot, name, name_len);
	ecs_set_qty(rs6, slot, qty);
	ecs_set_cap(rs6, slot, cap);
	store_touch();
	afford_touch();
	*out_id = id;
	return 0;
}

int ruleset6_test_churn_ids(void)
{
	uint32_t i;
	uint32_t start;
	uint32_t slot;

	if (rs6 == NULL)
		return -1;
	start = rs6->n;
	for (i = 0; i < ECS_ID_CAP; i++) {
		slot = ecs_spawn(rs6, 100000ull + i);
		if (slot == ECS_NONE)
			return -1;
		ecs_destroy(rs6, slot);
	}
	slot = ecs_spawn(rs6, 100000ull + ECS_ID_CAP);
	if (slot == ECS_NONE)
		return -1;
	ecs_destroy(rs6, slot);
	return rs6->n == start ? 0 : -1;
}

int ruleset6_test_set_actor_limit(uint32_t limit)
{
	if (limit == 0 || limit > PROTO_MAP6_AFFORD_ACTORS)
		return -1;
	afford_actor_limit = limit;
	return 0;
}

int ruleset6_test_set_terrain(int32_t x, int32_t y, uint32_t terrain)
{
	struct proto_map6_cell *cell;
	uint32_t slot;

	if (rs6 == NULL || x < 0 || y < 0)
		return -1;
	if ((uint32_t)x >= rs6->width || (uint32_t)y >= rs6->height)
		return -1;
	slot = (uint32_t)y * rs6->width + (uint32_t)x;
	if (slot >= rs6->cell_count)
		return -1;
	cell = &rs6->cells[slot];
	if (cell->x != x || cell->y != y)
		return -1;
	cell->terrain_id = terrain;
	cell->watermark = rs6->sim_tick;
	store_touch();
	afford_touch();
	return 0;
}

int ruleset6_test_toward(uint64_t self_id, int32_t tx, int32_t ty, uint16_t *action)
{
	uint32_t slot;
	uint16_t step = 0;
	int reach;

	if (rs6 == NULL || action == NULL)
		return -1;
	slot = ecs_find(rs6, self_id);
	if (slot == ECS_NONE || (rs6->mask[slot] & ECS_POS) == 0)
		return -1;
	reach = cap_toward(rs6, slot, tx, ty, &step);
	if (reach == 0)
		*action = step;
	return reach;
}

int ruleset6_test_shift(uint64_t self_id, uint16_t action)
{
	uint32_t slot;
	int32_t x;
	int32_t y;

	if (rs6 == NULL)
		return -1;
	if (action != (uint16_t)PROTO_ACTION_W && action != (uint16_t)PROTO_ACTION_A &&
	    action != (uint16_t)PROTO_ACTION_S && action != (uint16_t)PROTO_ACTION_D)
		return -1;
	slot = ecs_find(rs6, self_id);
	if (slot == ECS_NONE || (rs6->mask[slot] & ECS_POS) == 0)
		return -1;
	x = rs6->x[slot];
	y = rs6->y[slot];
	step_dest(action, &x, &y);
	place(rs6, slot, x, y);
	return 0;
}

int ruleset6_test_at(uint64_t self_id, int32_t *x, int32_t *y)
{
	uint32_t slot;

	if (rs6 == NULL || x == NULL || y == NULL)
		return -1;
	slot = ecs_find(rs6, self_id);
	if (slot == ECS_NONE || (rs6->mask[slot] & ECS_POS) == 0)
		return -1;
	*x = rs6->x[slot];
	*y = rs6->y[slot];
	return 0;
}

int ruleset6_test_clock(uint64_t *tick, uint64_t *world)
{
	if (rs6 == NULL || tick == NULL || world == NULL)
		return -1;
	*tick = rs6->sim_tick;
	*world = rs6->world_version;
	return 0;
}

int ruleset6_test_agent_version(uint64_t object_id, uint64_t *out)
{
	uint32_t slot;

	if (rs6 == NULL || out == NULL)
		return -1;
	slot = ecs_find(rs6, object_id);
	if (slot == ECS_NONE)
		return -1;
	*out = rs6->agent_version[slot];
	return 0;
}

int ruleset6_test_set_agent_version(uint64_t object_id, uint64_t version)
{
	uint32_t slot;

	if (rs6 == NULL)
		return -1;
	slot = ecs_find(rs6, object_id);
	if (slot == ECS_NONE)
		return -1;
	rs6->agent_version[slot] = version;
	return 0;
}

int ruleset6_test_last_agent(uint64_t *out)
{
	if (rs6 == NULL || out == NULL || rs6->result_n == 0)
		return -1;
	*out = rs6->results[rs6->result_n - 1u].agent_version;
	return 0;
}

int ruleset6_test_qty(uint64_t object_id, int32_t *out)
{
	uint32_t slot;

	if (rs6 == NULL || out == NULL)
		return -1;
	slot = ecs_find(rs6, object_id);
	if (slot == ECS_NONE || (rs6->mask[slot] & ECS_QTY) == 0)
		return -1;
	*out = rs6->qty[slot];
	return 0;
}

int ruleset6_test_capability(void *image, uint64_t actor, const char *text, uint16_t *code,
			     uint32_t *flag)
{
	struct proto_action slot;
	uint32_t before;
	uint32_t i;

	if (rs6 == NULL || image == NULL || text == NULL || code == NULL || flag == NULL)
		return -1;
	memset(&slot, 0, sizeof slot);
	slot.actor_id = actor;
	slot.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
	slot.seq = 1;
	before = rs6->result_n;
	ruleset6_apply_capability(image, &slot, (const uint8_t *)text, (uint32_t)strlen(text));
	for (i = rs6->result_n; i > before; i--) {
		struct proto_map6_result *row = &rs6->results[i - 1u];

		if (row->actor_id != actor)
			continue;
		*code = row->result_code;
		*flag = row->reserved1;
		return 0;
	}
	return -1;
}

int ruleset6_test_gm(int32_t x, int32_t y, uint64_t account)
{
	uint32_t slot;
	uint64_t id;

	if (rs6 == NULL || account == 0 || account >= PROTO_PLAYER_OBJECT_BASE)
		return -1;
	if (player_slot(rs6, account) != ECS_NONE)
		return 0;
	id = PROTO_PLAYER_OBJECT_BASE + account;
	slot = ecs_spawn(rs6, id);
	if (slot == ECS_NONE)
		return -1;
	if (ecs_set_player(rs6, slot, account) != 0) {
		destroy_slot(rs6, slot);
		return -1;
	}
	place(rs6, slot, x, y);
	ecs_set_kind(rs6, slot, RULESET6_KIND_PLAYER);
	rs6->health[slot] = 100;
	rs6->ident_kind[slot] = (uint8_t)PROTO_IDENTITY_PLAYER;
	rs6->ident_actor[slot] = account;
	rs6->mask[slot] |= ECS_VITALS | ECS_IDENTITY;
	rs6->gm[slot] = 1;
	return 0;
}

int ruleset6_test_afford_has(uint64_t actor, uint16_t action, uint64_t entity)
{
	const struct proto_map6_afford_actor *row;
	int idx;
	uint32_t i;

	row = find_actor(&afford_map, actor);
	if (row == NULL)
		return 0;
	idx = find_action(row, action);
	if (idx < 0)
		return 0;
	if (entity == 0)
		return 1;
	for (i = 0; i < row->actions[idx].target_count && i < PROTO_MAP6_AFFORD_TARGETS; i++) {
		if (row->actions[idx].targets[i].entity_id == entity)
			return 1;
	}
	return 0;
}

int ruleset6_test_afford_n(uint64_t actor, uint32_t *out)
{
	const struct proto_map6_afford_actor *row;

	if (out == NULL)
		return -1;
	row = find_actor(&afford_map, actor);
	*out = row == NULL ? 0u : row->action_count;
	return 0;
}

int ruleset6_test_set_empty_pack(uint64_t object_id)
{
	uint32_t slot;

	if (rs6 == NULL)
		return -1;
	slot = ecs_find(rs6, object_id);
	if (slot == ECS_NONE)
		return -1;
	rs6->mask[slot] |= ECS_INV;
	rs6->inv_n[slot] = 0;
	return 0;
}

/* 0 when the inventory component is set. *n is the item count. */
int ruleset6_test_has_pack(uint64_t object_id, uint32_t *n)
{
	uint32_t slot;

	if (rs6 == NULL || n == NULL)
		return -1;
	slot = ecs_find(rs6, object_id);
	if (slot == ECS_NONE)
		return -1;
	if ((rs6->mask[slot] & ECS_INV) == 0)
		return 1;
	*n = rs6->inv_n[slot];
	return 0;
}

int ruleset6_test_body(uint64_t object_id, uint32_t *kind, uint64_t *actor, uint32_t *caste,
		       uint32_t *inv_n, int32_t *qty, int *minded)
{
	uint32_t slot;

	if (rs6 == NULL || kind == NULL || actor == NULL || caste == NULL || inv_n == NULL ||
	    qty == NULL || minded == NULL)
		return -1;
	slot = ecs_find(rs6, object_id);
	if (slot == ECS_NONE)
		return -1;
	*kind = (rs6->mask[slot] & ECS_KIND) ? rs6->kind[slot] : 0;
	*actor = rs6->ident_actor[slot];
	*caste = rs6->caste_id[slot];
	*inv_n = rs6->inv_n[slot];
	if ((rs6->mask[slot] & ECS_QTY) != 0)
		*qty = rs6->qty[slot];
	else
		*qty = INT32_MIN;
	*minded = (rs6->mask[slot] & (ECS_VITALS | ECS_IDENTITY)) == (ECS_VITALS | ECS_IDENTITY);
	return 0;
}

int ruleset6_test_events_clear(void)
{
	test_event_n = 0;
	return 0;
}

int ruleset6_test_event_n(uint32_t *out)
{
	if (out == NULL)
		return -1;
	*out = test_event_n;
	return 0;
}

int ruleset6_test_event(uint32_t index, struct sim_event *out)
{
	if (out == NULL || index >= test_event_n)
		return -1;
	*out = test_events[index];
	return 0;
}

int ruleset6_test_last_result(uint16_t *code, uint64_t *target)
{
	struct proto_map6_result *row;

	if (rs6 == NULL || code == NULL || target == NULL || rs6->result_n == 0)
		return -1;
	row = &rs6->results[rs6->result_n - 1u];
	*code = row->result_code;
	*target = row->target_id;
	return 0;
}

int ruleset6_test_result(uint32_t index, uint16_t *action, uint16_t *code, uint64_t *target)
{
	struct proto_map6_result *row;

	if (rs6 == NULL || action == NULL || code == NULL || target == NULL ||
	    index >= rs6->result_n)
		return -1;
	row = &rs6->results[index];
	*action = row->action_id;
	*code = row->result_code;
	*target = row->target_id;
	return 0;
}

int ruleset6_test_held(uint64_t object_id, uint32_t index, uint64_t *out_id)
{
	uint32_t slot;

	if (rs6 == NULL || out_id == NULL)
		return -1;
	slot = ecs_find(rs6, object_id);
	if (slot == ECS_NONE || (rs6->mask[slot] & ECS_INV) == 0 || index >= rs6->inv_n[slot])
		return -1;
	*out_id = rs6->inv[slot][index];
	return 0;
}

int ruleset6_test_account(uint64_t object_id, uint64_t *out)
{
	uint32_t slot;

	if (rs6 == NULL || out == NULL)
		return -1;
	slot = ecs_find(rs6, object_id);
	if (slot == ECS_NONE || (rs6->mask[slot] & ECS_PLAYER) == 0)
		return -1;
	*out = rs6->account[slot];
	return 0;
}

/* Spawns into a holder's pack. A bag gets an empty pack and a capacity. */
int ruleset6_test_tuck(uint64_t holder_id, uint32_t kind, const char *name, uint16_t name_len,
		       int32_t qty, uint64_t *out_id)
{
	uint32_t who;
	uint32_t item;
	uint64_t id;

	if (rs6 == NULL || out_id == NULL || name_len > PROTO_MAP6_NAME_MAX)
		return -1;
	if (name_len != 0 && name == NULL)
		return -1;
	who = ecs_find(rs6, holder_id);
	if (who == ECS_NONE || rs6->inv_n[who] >= ECS_INV_CAP)
		return -1;
	id = take_id();
	if (id == 0)
		return -1;
	item = ecs_spawn(rs6, id);
	if (item == ECS_NONE)
		return -1;
	ecs_set_kind(rs6, item, kind);
	if (name_len != 0)
		ecs_set_name(rs6, item, name, name_len);
	ecs_set_qty(rs6, item, qty);
	if (kind == RULESET6_KIND_BAG) {
		ecs_set_cap(rs6, item, 100);
		rs6->mask[item] |= ECS_INV;
		rs6->inv_n[item] = 0;
	}
	ecs_clear_pos(rs6, item);
	if (ecs_inv_add(rs6, who, id) != 0) {
		destroy_slot(rs6, item);
		return -1;
	}
	store_touch();
	*out_id = id;
	return 0;
}

int ruleset6_test_move_into(uint64_t holder_id, uint64_t object_id)
{
	uint32_t who;
	uint32_t item;

	if (rs6 == NULL)
		return -1;
	who = ecs_find(rs6, holder_id);
	item = ecs_find(rs6, object_id);
	if (who == ECS_NONE || item == ECS_NONE || who == item)
		return -1;
	if (rs6->inv_n[who] >= ECS_INV_CAP)
		return -1;
	ecs_clear_pos(rs6, item);
	if (ecs_inv_add(rs6, who, object_id) != 0)
		return -1;
	store_touch();
	return 0;
}
#endif


int ruleset6_extract_viewport(const void *image, int32_t cx, int32_t cy,
			      struct proto_view6_window *win,
			      struct proto_map6_cell *cells)
{
	const struct proto_map6_chunk *chunk = image;
	const struct proto_map6_cell *src;
	int32_t width = 0;
	uint32_t height = 0;
	uint32_t i;
	int ly;
	int lx;

	if (image == NULL || win == NULL || cells == NULL)
		return -1;
	if (chunk->magic != PROTO_MAP6_MAGIC || chunk->version != (uint16_t)PROTO_MAP6_VERSION)
		return -1;
	if (chunk->cell_count == 0 || chunk->cell_count > PROTO_MAP6_CELL_CAP)
		return -1;
	src = (const struct proto_map6_cell *)(chunk + 1);
	for (i = 0; i < chunk->cell_count; i++) {
		if (src[i].y != 0 || src[i].x != width)
			break;
		width++;
	}
	if (width > 0 && chunk->cell_count % (uint32_t)width == 0)
		height = chunk->cell_count / (uint32_t)width;
	else
		width = 0;
	memset(win, 0, sizeof *win);
	win->origin_x = cx - (int32_t)PROTO_VIEW6_CENTER;
	win->origin_y = cy - (int32_t)PROTO_VIEW6_CENTER;
	win->world_gen = chunk->world_gen;
	for (ly = 0; ly < (int)PROTO_VIEW6_SIDE; ly++) {
		for (lx = 0; lx < (int)PROTO_VIEW6_SIDE; lx++) {
			struct proto_map6_cell *out =
				&cells[(uint32_t)ly * PROTO_VIEW6_SIDE + (uint32_t)lx];
			int32_t wx = win->origin_x + lx;
			int32_t wy = win->origin_y + ly;
			const struct proto_map6_cell *found = NULL;

			memset(out, 0, sizeof *out);
			out->x = wx;
			out->y = wy;
			if (width > 0 && wx >= 0 && wy >= 0 && wx < width &&
			    (uint32_t)wy < height) {
				const struct proto_map6_cell *c =
					&src[(uint32_t)wy * (uint32_t)width + (uint32_t)wx];

				if (c->x == wx && c->y == wy)
					found = c;
			}
			if (found == NULL) {
				for (i = 0; i < chunk->cell_count; i++) {
					if (src[i].x == wx && src[i].y == wy) {
						found = &src[i];
						break;
					}
				}
			}
			if (found != NULL) {
				*out = *found;
				out->x = wx;
				out->y = wy;
			}
		}
	}
	return 0;
}

const struct sim_ruleset *sim_ruleset6_export(void)
{
	return &ruleset6_export;
}
