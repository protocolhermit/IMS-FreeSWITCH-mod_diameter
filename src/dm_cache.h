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

#ifndef DM_CACHE_H
#define DM_CACHE_H

#include <switch.h>

/* Small TTL cache of decoded answers (Sh UDR etc.), keyed by a caller-built string. */
switch_event_t *dm_cache_get(const char *key);                     /* dup of the entry (caller destroys) or NULL */
uint64_t dm_cache_gen(void);                                       /* read before sending; any flush bumps it */
void dm_cache_put(const char *key, uint32_t app_id, switch_event_t *decoded, uint32_t ttl_ms, uint64_t gen);   /* dups decoded; dropped if a flush happened since gen */
void dm_cache_flush_app(uint32_t app_id);                          /* app_id 0 = everything */
int dm_cache_count(void);

#endif
