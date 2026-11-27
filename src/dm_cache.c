/*
 * mod_diameter - Diameter interface module for FreeSWITCH
 *
 * Copyright (C) 2026 Protocol Hermit protocolhermit@gmail.com
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "dm_cache.h"
#include <pthread.h>

#define DM_CACHE_MAX 1024   /* oldest entry is dropped past this */

typedef struct ent {
	char *key;
	uint32_t app;
	int64_t expires_ms;
	switch_event_t *ev;
	struct ent *next;       /* newest first */
} ent_t;

static ent_t *head;
static int count;
static uint64_t generation;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

static int64_t now_ms(void) { return switch_micro_time_now() / 1000; }

static void ent_free(ent_t *e) { switch_event_destroy(&e->ev); free(e->key); free(e); }

/* mu held: unlink and free entries matching pred (expired, or app) */
static void drop_if(int (*pred)(ent_t *, uint32_t), uint32_t arg)
{
	ent_t **pp = &head;
	while (*pp) {
		ent_t *e = *pp;
		if (pred(e, arg)) { *pp = e->next; ent_free(e); count--; }
		else pp = &e->next;
	}
}
static int is_expired(ent_t *e, uint32_t now32) { (void)now32; return e->expires_ms <= now_ms(); }
static int is_app(ent_t *e, uint32_t app) { return !app || e->app == app; }

switch_event_t *dm_cache_get(const char *key)
{
	ent_t *e;
	switch_event_t *dup = NULL;

	pthread_mutex_lock(&mu);
	for (e = head; e; e = e->next) {
		if (!strcmp(e->key, key)) {
			if (e->expires_ms > now_ms()) switch_event_dup(&dup, e->ev);
			break;
		}
	}
	pthread_mutex_unlock(&mu);
	return dup;
}

uint64_t dm_cache_gen(void)
{
	uint64_t g;
	pthread_mutex_lock(&mu);
	g = generation;
	pthread_mutex_unlock(&mu);
	return g;
}

void dm_cache_put(const char *key, uint32_t app_id, switch_event_t *decoded, uint32_t ttl_ms, uint64_t gen)
{
	ent_t *e, **pp;
	switch_event_t *dup = NULL;

	if (!ttl_ms || switch_event_dup(&dup, decoded) != SWITCH_STATUS_SUCCESS) return;
	e = calloc(1, sizeof(*e));
	switch_assert(e);
	e->key = strdup(key); e->app = app_id; e->ev = dup;
	e->expires_ms = now_ms() + ttl_ms;

	pthread_mutex_lock(&mu);
	if (gen != generation) {                            /* a PNR/PUR flushed while the request was in flight: answer may be stale */
		pthread_mutex_unlock(&mu);
		ent_free(e);
		return;
	}
	for (pp = &head; *pp; pp = &(*pp)->next) {          /* replace an existing entry for this key */
		if (!strcmp((*pp)->key, key)) { ent_t *old = *pp; *pp = old->next; ent_free(old); count--; break; }
	}
	drop_if(is_expired, 0);
	e->next = head; head = e; count++;
	while (count > DM_CACHE_MAX) {                      /* drop the oldest (tail) */
		for (pp = &head; (*pp)->next; pp = &(*pp)->next) ;
		ent_free(*pp); *pp = NULL; count--;
	}
	pthread_mutex_unlock(&mu);
}

void dm_cache_flush_app(uint32_t app_id)
{
	pthread_mutex_lock(&mu);
	generation++;
	drop_if(is_app, app_id);
	pthread_mutex_unlock(&mu);
}

int dm_cache_count(void)
{
	int n;
	pthread_mutex_lock(&mu);
	n = count;
	pthread_mutex_unlock(&mu);
	return n;
}
