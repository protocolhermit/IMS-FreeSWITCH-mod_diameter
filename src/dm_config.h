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

#ifndef DM_CONFIG_H
#define DM_CONFIG_H

#include <switch.h>
#include <freeDiameter/freeDiameter-host.h>
#include <freeDiameter/libfdcore.h>

typedef enum { DM_SRC_NONE = 0, DM_SRC_VAR, DM_SRC_CONST, DM_SRC_COUNTER } dm_avp_source_t;

/* RFC 6733 derived types that are not plain octets on the wire */
enum { DM_DT_NONE = 0, DM_DT_TIME, DM_DT_ADDRESS };

typedef struct dm_avp_tmpl {
	char *name;
	struct dict_object *dict_avp;
	enum dict_avp_basetype basetype;
	int dtype;                      /* DM_DT_*: derived type needing conversion (octetstring-based) */
	dm_avp_source_t source;
	char *value;                    /* channel-variable name or const literal; counter: variable holding the last number sent */
	int mandatory;
	int repeat;                     /* emit one AVP per <var>, <var>_2, <var>_3 ... */
	struct dm_avp_tmpl *children;   /* non-NULL => grouped */
	struct dm_avp_tmpl *next;
} dm_avp_tmpl_t;

typedef struct dm_command {
	char *name;
	uint32_t code;
	struct dict_object *dict_cmd_req;
	char *answer_result;            /* result name for inbound requests; NULL = DIAMETER_SUCCESS */
	uint32_t cache_ttl_ms;          /* >0: cache successful answers for this long, keyed by cache_key */
	char *cache_key;                /* comma-separated channel variables whose values identify the request */
	uint32_t answer_timeout_ms;     /* >0: wait this long for `diameter answer`, else answer_result */
	dm_avp_tmpl_t *avps;
	dm_avp_tmpl_t *answer_avps;     /* <answer> child: extra const AVPs added to the inbound answer */
	struct dm_command *next;
} dm_command_t;

typedef struct dm_application {
	char *name;
	uint32_t id;
	uint32_t vendor_id;             /* 0 = none */
	int keep_session;               /* 1 = reuse the Session-Id across requests of this app on a channel (Ro/Rf) */
	int acct;                       /* 1 = carry Acct-Application-Id (Rf/base accounting) */
	char *dest_realm;
	struct dict_object *dict_app;
	dm_command_t *commands;
	struct dm_application *next;
} dm_application_t;

typedef struct dm_dict_cache {
	struct dict_object *session_id;
	struct dict_object *dest_realm;
	struct dict_object *auth_app_id;
	struct dict_object *acct_app_id;
	struct dict_object *vendor_specific_app_id;
	struct dict_object *vendor_id;
} dm_dict_cache_t;

typedef struct dm_config {
	uint32_t default_timeout_ms;    /* default 5000 */
	int sanitize_crlf;              /* replace CR/LF in AVP values copied to channel vars (default 1) */
	int fail_fast;                  /* answer NO_PEER at once when no peer is in OPEN state (default 0: queue until timeout) */
	int log_avp_values;             /* DEBUG-log AVP values, not just names (default 0: may hold subscriber data) */
	dm_application_t *apps;
	dm_dict_cache_t cache;
} dm_config_t;

int dm_avp_dtype(struct dict_object *avp);
dm_avp_tmpl_t *dm_avp_list_clone(const dm_avp_tmpl_t *list);   /* deep copy, survives a config reload */
void dm_avp_list_free(dm_avp_tmpl_t *list);
dm_config_t *dm_config_load(void);   /* NULL + ERROR log on failure */
void dm_config_free(dm_config_t *cfg);
dm_application_t *dm_config_find_app(dm_config_t *cfg, const char *name);
dm_command_t *dm_config_find_cmd(dm_application_t *app, const char *name);

#endif /* DM_CONFIG_H */
