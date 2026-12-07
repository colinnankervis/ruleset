/* Sparse set for ruleset6. Included only by ruleset6/ruleset6.c.
 * Mutators run on the simulation world thread. The published
 * player id is not the dense index. Account lookup is the side
 * table. A contained item has no position.
 */

#ifndef SIM_ECS6_H
#define SIM_ECS6_H

#include "view/view.h"

#include <stdint.h>
#include <string.h>

#define ECS_MAX 1024u
#define ECS_INV_CAP 8u
#define ECS_SIDE PROTO_MAP6_SIDE_MAX
#define ECS_NONE 0xffffffffu
#define ECS_ID_CAP 2048u
#define ECS_ACCT_CAP 128u

#define ECS_POS 1u
#define ECS_KIND 2u
#define ECS_NAME 4u
#define ECS_QTY 8u
#define ECS_CAP 16u
#define ECS_INV 32u
#define ECS_PLAYER 64u
#define ECS_VITALS 128u
#define ECS_IDENTITY 256u

struct ecs_ref {
	uint64_t key;
	uint32_t slot;
	uint8_t state; /* 0 empty, 1 live, 2 tomb */
};

struct ecs_world {
	uint32_t n;
	uint32_t dense[ECS_MAX];
	uint32_t sparse[ECS_MAX];
	uint64_t id[ECS_MAX];
	uint32_t mask[ECS_MAX];
	int32_t x[ECS_MAX];
	int32_t y[ECS_MAX];
	uint32_t kind[ECS_MAX];
	uint16_t name_len[ECS_MAX];
	char name[ECS_MAX][PROTO_MAP6_NAME_MAX];
	int32_t qty[ECS_MAX];
	int32_t capv[ECS_MAX];
	uint32_t inv_n[ECS_MAX];
	uint64_t inv[ECS_MAX][ECS_INV_CAP];
	uint64_t account[ECS_MAX];
	uint8_t gm[ECS_MAX]; /* login role, not an OBJ6 component */
	uint8_t health[ECS_MAX];
	uint8_t thirst[ECS_MAX];
	uint8_t hunger[ECS_MAX];
	uint8_t ident_kind[ECS_MAX];
	uint8_t ident_singleton[ECS_MAX];
	uint16_t caste_len[ECS_MAX];
	uint64_t family_id[ECS_MAX]; /* stays 0. OBJ6 stores the field. */
	uint32_t caste_id[ECS_MAX]; /* caste.id, or 0 when this is not a unit. */
	uint64_t owner_account[ECS_MAX]; /* agent account. Not a player login. */
	uint64_t ident_actor[ECS_MAX];
	char caste[ECS_MAX][32];
	uint32_t cell_head[ECS_SIDE * ECS_SIDE];
	uint32_t cell_next[ECS_MAX];
	struct ecs_ref ids[ECS_ID_CAP];
	struct ecs_ref accts[ECS_ACCT_CAP];
	uint64_t next_id;
	uint64_t sim_tick;
	uint64_t generation;
	uint64_t world_version; /* not generation, not sim_tick */
	uint64_t agent_version[ECS_MAX]; /* per slot, 0 until that agent changes */
	uint64_t cross_actor; /* pending crossing stamp, else 0 */
	uint64_t cross_version; /* post-step value for cross_actor */
	uint32_t cell_count;
	uint32_t width;
	uint32_t height;
	uint64_t world_gen; /* constant for this world */
	struct proto_map6_cell cells[PROTO_MAP6_CELL_CAP];
	struct proto_map6_result results[PROTO_MAP6_RESULT_CAP];
	uint32_t result_n;
	void *rt;
};

static uint32_t ecs_mix(uint64_t key, uint32_t cap)
{
	key *= 0x9E3779B97F4A7C15ull;
	return (uint32_t)key & (cap - 1u);
}

static uint32_t ecs_ref_find(const struct ecs_ref *tab, uint32_t cap, uint64_t key)
{
	uint32_t i;
	uint32_t n;

	if (key == 0)
		return ECS_NONE;
	i = ecs_mix(key, cap);
	for (n = 0; n < cap; n++) {
		uint32_t j = (i + n) & (cap - 1u);

		if (tab[j].state == 0)
			return ECS_NONE;
		if (tab[j].state == 1 && tab[j].key == key)
			return tab[j].slot;
	}
	return ECS_NONE;
}

static int ecs_ref_put(struct ecs_ref *tab, uint32_t cap, uint64_t key, uint32_t slot)
{
	uint32_t i;
	uint32_t n;
	uint32_t tomb = ECS_NONE;

	if (key == 0)
		return -1;
	i = ecs_mix(key, cap);
	for (n = 0; n < cap; n++) {
		uint32_t j = (i + n) & (cap - 1u);

		if (tab[j].state == 1 && tab[j].key == key) {
			tab[j].slot = slot;
			return 0;
		}
		if (tab[j].state == 2 && tomb == ECS_NONE)
			tomb = j;
		if (tab[j].state == 0) {
			if (tomb != ECS_NONE)
				j = tomb;
			tab[j].key = key;
			tab[j].slot = slot;
			tab[j].state = 1;
			return 0;
		}
	}
	if (tomb != ECS_NONE) {
		tab[tomb].key = key;
		tab[tomb].slot = slot;
		tab[tomb].state = 1;
		return 0;
	}
	return -1;
}

static void ecs_ref_del(struct ecs_ref *tab, uint32_t cap, uint64_t key)
{
	uint32_t i;
	uint32_t n;

	if (key == 0)
		return;
	i = ecs_mix(key, cap);
	for (n = 0; n < cap; n++) {
		uint32_t j = (i + n) & (cap - 1u);

		if (tab[j].state == 0)
			return;
		if (tab[j].state == 1 && tab[j].key == key) {
			tab[j].state = 2;
			tab[j].key = 0;
			tab[j].slot = ECS_NONE;
			return;
		}
	}
}

static void ecs_init(struct ecs_world *w)
{
	uint32_t i;

	memset(w, 0, sizeof *w);
	for (i = 0; i < ECS_MAX; i++) {
		w->sparse[i] = ECS_NONE;
		w->cell_next[i] = ECS_NONE;
	}
	for (i = 0; i < ECS_SIDE * ECS_SIDE; i++)
		w->cell_head[i] = ECS_NONE;
	w->next_id = 1000u;
}

static int ecs_cell_index(int32_t x, int32_t y, uint32_t *out)
{
	if (x < 0 || y < 0 || x >= (int32_t)ECS_SIDE || y >= (int32_t)ECS_SIDE)
		return -1;
	*out = (uint32_t)y * ECS_SIDE + (uint32_t)x;
	return 0;
}

static void ecs_unlink(struct ecs_world *w, uint32_t slot)
{
	uint32_t idx;
	uint32_t *link;

	if ((w->mask[slot] & ECS_POS) == 0)
		return;
	if (ecs_cell_index(w->x[slot], w->y[slot], &idx) != 0)
		return;
	link = &w->cell_head[idx];
	while (*link != ECS_NONE) {
		if (*link == slot) {
			*link = w->cell_next[slot];
			w->cell_next[slot] = ECS_NONE;
			return;
		}
		link = &w->cell_next[*link];
	}
}

static uint32_t ecs_spawn(struct ecs_world *w, uint64_t object_id)
{
	uint32_t slot;

	if (object_id == 0 || w->n >= ECS_MAX)
		return ECS_NONE;
	if (ecs_ref_find(w->ids, ECS_ID_CAP, object_id) != ECS_NONE)
		return ECS_NONE;
	for (slot = 0; slot < ECS_MAX; slot++) {
		if (w->sparse[slot] == ECS_NONE)
			break;
	}
	if (slot == ECS_MAX)
		return ECS_NONE;
	if (ecs_ref_put(w->ids, ECS_ID_CAP, object_id, slot) != 0)
		return ECS_NONE;
	w->dense[w->n] = slot;
	w->sparse[slot] = w->n;
	w->n++;
	w->id[slot] = object_id;
	w->mask[slot] = 0;
	w->cell_next[slot] = ECS_NONE;
	w->inv_n[slot] = 0;
	w->gm[slot] = 0;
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
	return slot;
}

static void ecs_destroy(struct ecs_world *w, uint32_t slot)
{
	uint32_t di;
	uint32_t last;

	if (slot >= ECS_MAX || w->sparse[slot] == ECS_NONE)
		return;
	ecs_unlink(w, slot);
	ecs_ref_del(w->ids, ECS_ID_CAP, w->id[slot]);
	if (w->mask[slot] & ECS_PLAYER)
		ecs_ref_del(w->accts, ECS_ACCT_CAP, w->account[slot]);
	di = w->sparse[slot];
	last = w->dense[w->n - 1u];
	w->dense[di] = last;
	w->sparse[last] = di;
	w->n--;
	w->sparse[slot] = ECS_NONE;
	w->id[slot] = 0;
	w->mask[slot] = 0;
	w->inv_n[slot] = 0;
	w->account[slot] = 0;
	w->gm[slot] = 0;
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
}

static uint32_t ecs_find(const struct ecs_world *w, uint64_t object_id)
{
	return ecs_ref_find(w->ids, ECS_ID_CAP, object_id);
}

static uint32_t ecs_find_account(const struct ecs_world *w, uint64_t account)
{
	return ecs_ref_find(w->accts, ECS_ACCT_CAP, account);
}

static void ecs_set_pos(struct ecs_world *w, uint32_t slot, int32_t x, int32_t y)
{
	uint32_t idx;

	ecs_unlink(w, slot);
	w->x[slot] = x;
	w->y[slot] = y;
	w->mask[slot] |= ECS_POS;
	if (ecs_cell_index(x, y, &idx) != 0)
		return;
	w->cell_next[slot] = w->cell_head[idx];
	w->cell_head[idx] = slot;
}

static void ecs_clear_pos(struct ecs_world *w, uint32_t slot)
{
	ecs_unlink(w, slot);
	w->mask[slot] &= ~ECS_POS;
}

static void ecs_set_kind(struct ecs_world *w, uint32_t slot, uint32_t kind)
{
	w->kind[slot] = kind;
	w->mask[slot] |= ECS_KIND;
}

static void ecs_set_name(struct ecs_world *w, uint32_t slot, const char *bytes, uint16_t len)
{
	if (len > PROTO_MAP6_NAME_MAX)
		len = PROTO_MAP6_NAME_MAX;
	memset(w->name[slot], 0, PROTO_MAP6_NAME_MAX);
	if (len != 0 && bytes != NULL)
		memcpy(w->name[slot], bytes, len);
	w->name_len[slot] = len;
	w->mask[slot] |= ECS_NAME;
}

static void ecs_set_qty(struct ecs_world *w, uint32_t slot, int32_t qty)
{
	w->qty[slot] = qty;
	w->mask[slot] |= ECS_QTY;
}

static void ecs_set_cap(struct ecs_world *w, uint32_t slot, int32_t cap)
{
	w->capv[slot] = cap;
	w->mask[slot] |= ECS_CAP;
}

static int ecs_set_player(struct ecs_world *w, uint32_t slot, uint64_t account)
{
	if (account == 0)
		return -1;
	if (w->mask[slot] & ECS_PLAYER)
		ecs_ref_del(w->accts, ECS_ACCT_CAP, w->account[slot]);
	if (ecs_ref_put(w->accts, ECS_ACCT_CAP, account, slot) != 0)
		return -1;
	w->account[slot] = account;
	w->mask[slot] |= ECS_PLAYER;
	return 0;
}

static int ecs_inv_add(struct ecs_world *w, uint32_t slot, uint64_t object_id)
{
	if (w->inv_n[slot] >= ECS_INV_CAP)
		return -1;
	w->inv[slot][w->inv_n[slot]++] = object_id;
	w->mask[slot] |= ECS_INV;
	return 0;
}

/* Removes the first equal id and shifts the tail down by one.
 * Returns 0, or -1 if the id is not in the list. Does not clear ECS_INV.
 * The vacated tail slot is cleared to 0.
 */
static int ecs_inv_remove(struct ecs_world *w, uint32_t slot, uint64_t object_id)
{
	uint32_t i;
	uint32_t j;
	uint32_t n = w->inv_n[slot];

	if (n > ECS_INV_CAP)
		n = ECS_INV_CAP;
	for (i = 0; i < n; i++) {
		if (w->inv[slot][i] != object_id)
			continue;
		for (j = i; j + 1u < n; j++)
			w->inv[slot][j] = w->inv[slot][j + 1u];
		w->inv[slot][n - 1u] = 0;
		w->inv_n[slot] = n - 1u;
		w->mask[slot] |= ECS_INV;
		return 0;
	}
	return -1;
}

/* Inserts id at index, shifting the tail up. Valid range is
 * 0 <= index && index <= inv_n. index == inv_n appends. Returns 0,
 * or -1 if the list is full or index > inv_n.
 */
static int ecs_inv_insert(struct ecs_world *w, uint32_t slot, uint32_t index,
			  uint64_t object_id)
{
	uint32_t i;
	uint32_t n = w->inv_n[slot];

	if (n > ECS_INV_CAP || n >= ECS_INV_CAP || index > n)
		return -1;
	for (i = n; i > index; i--)
		w->inv[slot][i] = w->inv[slot][i - 1u];
	w->inv[slot][index] = object_id;
	w->inv_n[slot] = n + 1u;
	w->mask[slot] |= ECS_INV;
	return 0;
}

/* Writes occupants of one cell into out. Returns how many. */
static uint32_t ecs_at(const struct ecs_world *w, int32_t x, int32_t y,
		       uint32_t *out, uint32_t cap)
{
	uint32_t idx;
	uint32_t slot;
	uint32_t n = 0;

	if (ecs_cell_index(x, y, &idx) != 0)
		return 0;
	for (slot = w->cell_head[idx]; slot != ECS_NONE; slot = w->cell_next[slot]) {
		if (n >= cap)
			break;
		out[n++] = slot;
	}
	return n;
}

#endif
