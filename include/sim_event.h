/* One simulation event. The world thread fills this record and
 * enqueues it. The logging thread is the only writer and the only
 * place that chooses simulation_log or simulation_trace. MySQL is
 * not used here. Rank comes from sim_event_rank of the whole event.
 * A caller-supplied rank is not the routing decision. The history
 * cutoff lives in the simulation, not in this header.
 */

#ifndef SIM_EVENT_H
#define SIM_EVENT_H

#include "queue/queue.h"

#include <stdint.h>
#include <string.h>

enum sim_event_kind {
	SIM_EVENT_NONE = 0,
	SIM_EVENT_WORLD_START,
	SIM_EVENT_WORLD_STOP,
	SIM_EVENT_SESSION_START,
	SIM_EVENT_SESSION_STOP,
	SIM_EVENT_SEASON,
	SIM_EVENT_BATTLE,
	SIM_EVENT_FIRST_CONTACT,
	SIM_EVENT_ENTITY_CREATED,
	SIM_EVENT_ENTITY_DESTROYED,
	SIM_EVENT_ENTITY_RELEASED,
	SIM_EVENT_TRACE_MODE,
	SIM_EVENT_TRACE_TARGET,
	SIM_EVENT_COMMAND_REJECTED,
	SIM_EVENT_COMMAND_ACCEPTED,
	SIM_EVENT_POSITION_SETTLED,
	SIM_EVENT_INVENTORY_CHANGE,
	SIM_EVENT_VITALS_CHANGE,
	SIM_EVENT_AFFORDANCE_REBUILT,
	SIM_EVENT_LOG_DROP,
	SIM_EVENT_BIRTH,
	SIM_EVENT_DEATH
};

/* Runtime trace filter. Off drops trace rows. All keeps them.
 * Entity keeps a row whose actor, target, or entity matches.
 */
enum {
	SIM_TRACE_OFF = 0,
	SIM_TRACE_ALL = 1,
	SIM_TRACE_ENTITY = 2
};

#define SIM_EVENT_TEXT 64u

/* entity_id and target_id are bodies. entity_kind is the primary
 * body's designation. target_kind is the other body's designation.
 * target_actor_id is that body's mind, unset when it has none.
 * No target leaves target_id unset. resource_kind is the flowed
 * designation on a transfer, and is unset on a pure existence row.
 * actor_id is the mind. caste_id and x, y are the writer's caste
 * and cell when the write has them. first_contact stores the
 * watcher as the primary body and the body seen as the target.
 * Designations are 51 deer corpse, 11 meat, 20 hall, 30 player,
 * 31 dead player, 40 unit, 41 dead unit, and 50 living deer.
 * 30 is the player. 40 is the unit. The column note is
 * historian/docs/architecture/schema.md.
 */
struct sim_event {
	uint16_t kind;
	uint64_t actor_id;
	uint64_t target_id;
	uint16_t action_id;
	uint64_t entity_id;
	uint32_t target_kind;
	char old_value[SIM_EVENT_TEXT];
	char new_value[SIM_EVENT_TEXT];
	char detail[SIM_EVENT_TEXT];
	uint8_t rank;
	uint8_t have_actor;
	uint8_t have_target;
	uint8_t have_action;
	uint8_t have_entity;
	uint8_t have_target_kind;
	uint8_t have_old;
	uint8_t have_new;
	uint8_t have_detail;
	uint64_t sim_tick;
	uint64_t generation;
	uint64_t world_version;
	uint64_t caste_id;
	uint64_t target_actor_id;
	uint32_t entity_kind;
	uint32_t resource_kind;
	int32_t x;
	int32_t y;
	int32_t amount;
	char source[8];
	uint8_t have_caste;
	uint8_t have_target_actor;
	uint8_t have_entity_kind;
	uint8_t have_resource_kind;
	uint8_t have_xy;
	uint8_t have_amount;
	uint8_t have_source;
};

typedef void (*ruleset6_log_fn)(const struct sim_event *ev);

/* Stderr text for the store loader. Not a journal row. */
typedef void (*ruleset6_note_fn)(const char *line);

void ruleset6_set_log(ruleset6_log_fn fn);
void ruleset6_set_note(ruleset6_note_fn fn);
void ruleset6_set_trace(int on);
void ruleset6_clock(uint64_t *tick, uint64_t *gen, uint64_t *world);
void ruleset6_request_full(void);
/* Records PROTO_RESULT_OK for a step whose body has already left
 * this leaf. The following tick close publishes the row.
 */
void ruleset6_note_crossed(void *state, const struct proto_action *slot);

static inline int sim_detail_is(const struct sim_event *ev, const char *word)
{
	return ev->have_detail && strcmp(ev->detail, word) == 0;
}

static inline int sim_action_is(const struct sim_event *ev, uint16_t id)
{
	return ev->have_action && ev->action_id == id;
}

/* Harvest, deposit, and withdraw, including a later craft that
 * reuses these words. Pickup and drop are not economy.
 */
static inline int sim_event_economy(const struct sim_event *ev)
{
	return sim_detail_is(ev, "harvest") || sim_detail_is(ev, "deposit") ||
	       sim_detail_is(ev, "withdraw") ||
	       sim_action_is(ev, (uint16_t)PROTO_ACTION_HARVEST) ||
	       sim_action_is(ev, (uint16_t)PROTO_ACTION_DEPOSIT) ||
	       sim_action_is(ev, (uint16_t)PROTO_ACTION_WITHDRAW);
}

/* Rank 6 is unused. 7 and 8 sit above the default history cutoff.
 * 9 and 10 are the trace controls.
 */
static inline int sim_event_rank(const struct sim_event *ev)
{
	if (ev == NULL)
		return 0;
	switch (ev->kind) {
	case SIM_EVENT_WORLD_START:
	case SIM_EVENT_WORLD_STOP:
	case SIM_EVENT_SESSION_START:
	case SIM_EVENT_SESSION_STOP:
	case SIM_EVENT_SEASON:
	case SIM_EVENT_BATTLE:
	case SIM_EVENT_FIRST_CONTACT:
		return 1;
	case SIM_EVENT_ENTITY_CREATED:
	case SIM_EVENT_ENTITY_DESTROYED:
	case SIM_EVENT_ENTITY_RELEASED:
	case SIM_EVENT_LOG_DROP:
	case SIM_EVENT_BIRTH:
	case SIM_EVENT_DEATH:
		return 2;
	case SIM_EVENT_INVENTORY_CHANGE:
		return sim_event_economy(ev) ? 3 : 8;
	case SIM_EVENT_COMMAND_REJECTED:
		return sim_event_economy(ev) ? 4 : 7;
	case SIM_EVENT_COMMAND_ACCEPTED:
		if (sim_action_is(ev, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN) &&
		    sim_detail_is(ev, "terrain"))
			return 5;
		return 7;
	case SIM_EVENT_POSITION_SETTLED:
		return 7;
	case SIM_EVENT_VITALS_CHANGE:
	case SIM_EVENT_AFFORDANCE_REBUILT:
		return 8;
	case SIM_EVENT_TRACE_MODE:
		return 9;
	case SIM_EVENT_TRACE_TARGET:
		return 10;
	default:
		return 0;
	}
}

static inline int sim_event_is_control(uint16_t kind)
{
	return kind == SIM_EVENT_TRACE_MODE || kind == SIM_EVENT_TRACE_TARGET;
}

/* 1 when this row passes the logger's current mode. Control rows
 * are decided by the caller. Off rejects every row.
 */
static inline int sim_event_keep(const struct sim_event *ev, int mode, uint64_t entity)
{
	if (ev == NULL)
		return 0;
	if (mode == SIM_TRACE_ALL)
		return 1;
	if (mode != SIM_TRACE_ENTITY)
		return 0;
	if (ev->have_actor && ev->actor_id == entity)
		return 1;
	if (ev->have_target && ev->target_id == entity)
		return 1;
	if (ev->have_entity && ev->entity_id == entity)
		return 1;
	return 0;
}

static inline const char *sim_event_kind_name(uint16_t kind)
{
	switch (kind) {
	case SIM_EVENT_WORLD_START:
		return "world_start";
	case SIM_EVENT_WORLD_STOP:
		return "world_stop";
	case SIM_EVENT_SESSION_START:
		return "session_start";
	case SIM_EVENT_SESSION_STOP:
		return "session_stop";
	case SIM_EVENT_SEASON:
		return "season";
	case SIM_EVENT_BATTLE:
		return "battle";
	case SIM_EVENT_FIRST_CONTACT:
		return "first_contact";
	case SIM_EVENT_ENTITY_CREATED:
		return "entity_created";
	case SIM_EVENT_ENTITY_DESTROYED:
		return "entity_destroyed";
	case SIM_EVENT_ENTITY_RELEASED:
		return "entity_released";
	case SIM_EVENT_TRACE_MODE:
		return "trace_mode";
	case SIM_EVENT_TRACE_TARGET:
		return "trace_target";
	case SIM_EVENT_COMMAND_REJECTED:
		return "command_rejected";
	case SIM_EVENT_COMMAND_ACCEPTED:
		return "command_accepted";
	case SIM_EVENT_POSITION_SETTLED:
		return "position_settled";
	case SIM_EVENT_INVENTORY_CHANGE:
		return "inventory_change";
	case SIM_EVENT_VITALS_CHANGE:
		return "vitals_change";
	case SIM_EVENT_AFFORDANCE_REBUILT:
		return "affordance_rebuilt";
	case SIM_EVENT_LOG_DROP:
		return "log_drop";
	case SIM_EVENT_BIRTH:
		return "birth";
	case SIM_EVENT_DEATH:
		return "death";
	default:
		return NULL;
	}
}

#endif
