/* One simulation event. The world thread fills this record and
 * enqueues it. The logging thread is the only writer and the only
 * place that chooses simulation_log or simulation_trace. MySQL is
 * not used here. Rank comes from sim_event_rank. A caller-supplied
 * rank is not the routing decision.
 */

#ifndef SIM_EVENT_H
#define SIM_EVENT_H

#include <stdint.h>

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
	SIM_EVENT_LOG_DROP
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
};

typedef void (*ruleset5_log_fn)(const struct sim_event *ev);

void ruleset5_set_log(ruleset5_log_fn fn);
void ruleset5_set_trace(int on);
/* world may be NULL. Tick and generation keep their own meaning. */
void ruleset5_clock(uint64_t *tick, uint64_t *gen, uint64_t *world);
/* The next project() writes a full snapshot. */
void ruleset5_request_full(void);

typedef void (*ruleset6_log_fn)(const struct sim_event *ev);

void ruleset6_set_log(ruleset6_log_fn fn);
void ruleset6_set_trace(int on);
void ruleset6_clock(uint64_t *tick, uint64_t *gen, uint64_t *world);
void ruleset6_request_full(void);

static inline int sim_event_rank(uint16_t kind)
{
	switch (kind) {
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
	case SIM_EVENT_TRACE_MODE:
	case SIM_EVENT_TRACE_TARGET:
	case SIM_EVENT_LOG_DROP:
		return 2;
	case SIM_EVENT_COMMAND_REJECTED:
		return 3;
	case SIM_EVENT_COMMAND_ACCEPTED:
		return 4;
	case SIM_EVENT_POSITION_SETTLED:
		return 5;
	case SIM_EVENT_INVENTORY_CHANGE:
		return 6;
	case SIM_EVENT_VITALS_CHANGE:
		return 7;
	case SIM_EVENT_AFFORDANCE_REBUILT:
		return 8;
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
	default:
		return NULL;
	}
}

#endif
