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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* dladdr */
#endif
#include <switch.h>
#include <freeDiameter/freeDiameter-host.h>
#include <freeDiameter/libfdcore.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include "dm_num.h"
#include "dm_config.h"
#include "dm_codec.h"
#include "dm_transaction.h"
#include "dm_cache.h"

SWITCH_MODULE_LOAD_FUNCTION(mod_diameter_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_diameter_shutdown);
SWITCH_MODULE_DEFINITION(mod_diameter, mod_diameter_load, mod_diameter_shutdown, NULL);

static struct {
	int fd_started;
	dm_config_t *cfg;
	switch_thread_rwlock_t *cfg_rwlock;
} globals;

/* Reads only the freediameter-config setting; full config parsing arrives with dm_config. */
static char *dm_fdconf_path(switch_memory_pool_t *pool)
{
	switch_xml_t cfg, xml, settings, param;
	char *path = NULL;

	if (!(xml = switch_xml_open_cfg("diameter.conf", &cfg, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "diameter: cannot open diameter.conf\n");
		return NULL;
	}
	if ((settings = switch_xml_child(cfg, "settings"))) {
		for (param = switch_xml_child(settings, "param"); param; param = param->next) {
			const char *name = switch_xml_attr_soft(param, "name");
			const char *val = switch_xml_attr_soft(param, "value");
			if (!strcasecmp(name, "freediameter-config")) {
				path = switch_core_strdup(pool, val);
			}
		}
	}
	switch_xml_free(xml);
	return path;
}

#define DM_MAX_TIMEOUT_MS 60000   /* a request holds the channel thread; don't let a typo park it for days */

static void parse_kv(char *str, const char **app, const char **cmd, uint32_t *timeout, int *faf)
{
	char *argv[8] = { 0 };
	int argc = switch_separate_string(str, ' ', argv, (sizeof(argv) / sizeof(argv[0])));
	int i;

	for (i = 0; i < argc; i++) {
		char *eq = strchr(argv[i], '=');
		if (!eq) continue;
		*eq++ = '\0';
		if (!strcasecmp(argv[i], "app")) *app = eq;
		else if (!strcasecmp(argv[i], "command")) *cmd = eq;
		else if (!strcasecmp(argv[i], "timeout")) *timeout = (uint32_t)strtoul(eq, NULL, 10);
		else if (!strcasecmp(argv[i], "fire-and-forget")) *faf = switch_true(eq);
	}
}

/* drop the previous request's results so any later failure (local error,
 * timeout, error answer) can't be mistaken for the earlier grant */
static void clear_results(switch_channel_t *channel)
{
	switch_event_t *vars = NULL;
	switch_event_header_t *vh;
	switch_channel_set_variable(channel, "diameter_result_code", NULL);
	switch_channel_set_variable(channel, "diameter_result_class", NULL);
	switch_channel_set_variable(channel, "diameter_error_detail", NULL);
	switch_channel_set_variable(channel, "diameter_cache", NULL);
	if (switch_channel_get_variables(channel, &vars) == SWITCH_STATUS_SUCCESS) {
		for (vh = vars->headers; vh; vh = vh->next) {
			if (!strncmp(vh->name, "diameter_avp_", 13)) switch_channel_set_variable(channel, vh->name, NULL);
		}
		switch_event_destroy(&vars);
	}
}

static void local_error(switch_channel_t *channel, const char *result, const char *detail)
{
	switch_channel_set_variable(channel, "diameter_result", result);
	switch_channel_set_variable(channel, "diameter_result_class", "LOCAL_ERROR");
	if (detail) switch_channel_set_variable(channel, "diameter_error_detail", detail);
}

/* CR/LF in a peer-supplied value could split a SIP header if the dialplan copies it into one */
static void set_avp_var(switch_channel_t *channel, const char *name, const char *value, int sanitize)
{
	if (sanitize && value && strpbrk(value, "\r\n")) {
		char *dup = strdup(value), *p;
		for (p = dup; *p; p++) if (*p == '\r' || *p == '\n') *p = ' ';
		switch_channel_set_variable(channel, name, dup);
		free(dup);
	} else {
		switch_channel_set_variable(channel, name, value);
	}
}

/* "<app>|<cmd>|<val1>|<val2>" from the command's cache-key variables; NULL if any is unset */
static char *cache_key_for(switch_channel_t *channel, const char *app, const char *cmd, const char *vars)
{
	char *dup = strdup(vars), *tok, *save = NULL, *key = NULL;
	switch_stream_handle_t st = { 0 };

	SWITCH_STANDARD_STREAM(st);
	st.write_function(&st, "%s|%s", app, cmd);
	for (tok = strtok_r(dup, ", ", &save); tok; tok = strtok_r(NULL, ", ", &save)) {
		const char *v = switch_channel_get_variable(channel, tok);
		if (zstr(v)) goto done;
		st.write_function(&st, "|%s", v);
	}
	key = strdup(st.data);
done:
	free(dup);
	free(st.data);
	return key;
}

/* decoded answer -> diameter_result_code/class and diameter_avp_* channel variables */
static void apply_decoded(switch_channel_t *channel, switch_event_t *decoded, int sanitize)
{
	switch_event_header_t *h;
	const char *rc = switch_event_get_header(decoded, "DM-Result-Code");

	if (rc) {
		uint64_t n;
		switch_channel_set_variable(channel, "diameter_result_code", rc);
		switch_channel_set_variable(channel, "diameter_result_class",
									dm_parse_u64(rc, &n, UINT32_MAX) ? "UNKNOWN" : dm_rc_class(n));
	}
	for (h = decoded->headers; h; h = h->next) {
		if (!strncmp(h->name, "AVP-", 4)) {
			char varname[600];
			switch_snprintf(varname, sizeof(varname), "diameter_avp_%s", h->name + 4);
			set_avp_var(channel, varname, h->value, sanitize);
		}
	}
}

/* 1 if a peer is OPEN and can take this application (advertised it, or is a relay):
 * an open HSS must not make an Ro request look deliverable when the OCS is down */
static int peer_open_for(uint32_t app_id)
{
	struct fd_list *l, *a;
	int open = 0;

	pthread_rwlock_rdlock(&fd_g_peers_rw);
	for (l = fd_g_peers.next; l != &fd_g_peers && !open; l = l->next) {
		struct peer_hdr *ph = (struct peer_hdr *)l;
		if (fd_peer_get_state(ph) != STATE_OPEN) continue;
		open = ph->info.runtime.pir_relay;
		for (a = ph->info.runtime.pir_apps.next; !open && a != &ph->info.runtime.pir_apps; a = a->next) {
			open = ((struct fd_app *)a)->appid == app_id;
		}
	}
	pthread_rwlock_unlock(&fd_g_peers_rw);
	return open;
}

/* Encodes and sends one request for a channel. faf: results only via the diameter::answer event. */
static void do_request(switch_core_session_t *session, const char *app_name, const char *cmd_name,
					   uint32_t timeout, int faf)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	dm_application_t *app;
	dm_command_t *cmd;
	struct msg *m = NULL;
	char *err = NULL;
	dm_transaction_t *tx;
	int sanitize, keep_session;
	char app_nm[64], *ckey = NULL;
	uint32_t cache_ttl = 0, app_id;
	uint64_t cache_gen = 0;

	if (!faf) clear_results(channel);

	switch_thread_rwlock_rdlock(globals.cfg_rwlock);
	app = app_name ? dm_config_find_app(globals.cfg, app_name) : NULL;
	cmd = (app && cmd_name) ? dm_config_find_cmd(app, cmd_name) : NULL;
	if (!app || !cmd) {
		switch_thread_rwlock_unlock(globals.cfg_rwlock);
		local_error(channel, "LOCAL_BAD_REQUEST", "unknown app/command");
		return;
	}
	if (!timeout) timeout = globals.cfg->default_timeout_ms;
	if (timeout > DM_MAX_TIMEOUT_MS) timeout = DM_MAX_TIMEOUT_MS;
	sanitize = globals.cfg->sanitize_crlf;
	keep_session = app->keep_session;
	app_id = app->id;
	if (!faf && cmd->cache_ttl_ms && (ckey = cache_key_for(channel, app->name, cmd->name, cmd->cache_key))) {
		switch_event_t *hit = dm_cache_get(ckey);
		if (hit) {                         /* answered from cache: no peer, no blocking */
			switch_thread_rwlock_unlock(globals.cfg_rwlock);
			switch_channel_set_variable(channel, "diameter_result", "OK");
			switch_channel_set_variable(channel, "diameter_cache", "hit");
			apply_decoded(channel, hit, sanitize);
			switch_event_destroy(&hit);
			free(ckey);
			return;
		}
		cache_ttl = cmd->cache_ttl_ms;
		cache_gen = dm_cache_gen();
		switch_channel_set_variable(channel, "diameter_cache", "miss");
	}
	snprintf(app_nm, sizeof(app_nm), "%s", app->name);   /* app is freed by a reload once the lock drops */
	if (globals.cfg->fail_fast && !peer_open_for(app->id)) {
		switch_thread_rwlock_unlock(globals.cfg_rwlock);
		local_error(channel, "NO_PEER", "no Diameter peer in OPEN state");
		free(ckey);
		return;
	}

	if (dm_codec_encode(globals.cfg, app, cmd, channel, NULL, &m, &err) != SWITCH_STATUS_SUCCESS) {
		switch_thread_rwlock_unlock(globals.cfg_rwlock);
		local_error(channel, (err && !strcmp(err, DM_ERR_INTERNAL)) ? "LOCAL_ENCODE_ERROR" : "LOCAL_MISSING_AVP", err);
		free(err);
		free(ckey);
		return;
	}
	tx = dm_tx_send(&m, timeout, faf, switch_core_session_get_uuid(session), app->name, cmd->name);
	switch_thread_rwlock_unlock(globals.cfg_rwlock);   /* templates not needed past encode */

	if (faf) {
		if (!tx) local_error(channel, "SEND_FAILED", NULL);
		else dm_tx_unref(tx);
		return;
	}

	dm_tx_wait(tx, timeout);
	switch_channel_set_variable(channel, "diameter_result", dm_tx_result(tx));
	/* default class when there is no Result-Code: no answer (TIMEOUT/SEND_FAILED) vs odd answer */
	switch_channel_set_variable(channel, "diameter_result_class", strcmp(dm_tx_result(tx), "OK") ? "NO_ANSWER" : "UNKNOWN");
	if (dm_tx_decoded(tx)) {
		const char *rc = switch_event_get_header(dm_tx_decoded(tx), "DM-Result-Code");
		apply_decoded(channel, dm_tx_decoded(tx), sanitize);
		/* only a clean 2xxx answer is worth replaying */
		if (ckey && cache_ttl && rc && strlen(rc) == 4 && rc[0] == '2') {
			dm_cache_put(ckey, app_id, dm_tx_decoded(tx), cache_ttl, cache_gen);
		}
	}
	if (!strcmp(dm_tx_result(tx), "OK") && !ckey) dm_cache_flush_app(app_id);   /* PUR/SNR etc. changed the data */
	free(ckey);
	if (keep_session) {   /* CCR-U/T and ACR interim/stop must reuse the first request's Session-Id */
		char kname[96];
		const char *sid = switch_channel_get_variable(channel, "diameter_avp_Session-Id");
		snprintf(kname, sizeof(kname), "diameter_session_id_%s", app_nm);
		if (sid && zstr(switch_channel_get_variable(channel, kname))) switch_channel_set_variable(channel, kname, sid);
	}
	dm_tx_unref(tx);
}

SWITCH_STANDARD_APP(diameter_request_function)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	const char *app_name = NULL, *cmd_name = NULL;
	uint32_t timeout = 0;
	int faf = 0;
	char *mydata;

	if (zstr(data)) {
		clear_results(channel);   /* don't leave the previous request's results next to this error */
		local_error(channel, "LOCAL_BAD_REQUEST", "usage: app=<name> command=<name>");
		return;
	}
	mydata = switch_core_session_strdup(session, data);
	parse_kv(mydata, &app_name, &cmd_name, &timeout, &faf);
	do_request(session, app_name, cmd_name, timeout, faf);
}

/* diameter_on_hangup app=<A> command=<C> [timeout=<ms>] [set:<var>=<val> ...]
 * Queues a fire-and-forget request to be sent when the channel hangs up, however it ends
 * (e.g. Ro CCR-Terminate / Rf ACR-Stop). set: tokens are applied just before sending so the
 * template can switch e.g. cc_request_type. Several calls queue several requests. */
#define DM_HANGUP_VAR "diameter_hangup_reqs"

static switch_status_t dm_on_hangup(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	const char *q = switch_channel_get_variable(channel, DM_HANGUP_VAR);
	char *buf, *reqs[16] = { 0 };
	int n, i;

	if (zstr(q) || !(buf = strdup(q))) return SWITCH_STATUS_SUCCESS;
	n = switch_separate_string(buf, '|', reqs, 16);
	for (i = 0; i < n; i++) {
		char *argv[16] = { 0 }, *eq;
		const char *app_name = NULL, *cmd_name = NULL;
		uint32_t timeout = 0;
		int faf = 1, j, argc = switch_separate_string(reqs[i], ' ', argv, 16);

		for (j = 0; j < argc; j++) {
			if (!strncasecmp(argv[j], "set:", 4) && (eq = strchr(argv[j], '='))) {
				*eq++ = '\0';
				switch_channel_set_variable(channel, argv[j] + 4, eq);
			}
		}
		for (j = 0; j < argc; j++) {
			if (!strncasecmp(argv[j], "set:", 4)) continue;
			if ((eq = strchr(argv[j], '='))) {            /* set: tokens were already split above */
				*eq++ = '\0';
				if (!strcasecmp(argv[j], "app")) app_name = eq;
				else if (!strcasecmp(argv[j], "command")) cmd_name = eq;
				else if (!strcasecmp(argv[j], "timeout")) timeout = (uint32_t)strtoul(eq, NULL, 10);
			}
		}
		do_request(session, app_name, cmd_name, timeout, faf);
	}
	free(buf);
	return SWITCH_STATUS_SUCCESS;
}

static const switch_state_handler_table_t dm_hangup_handler = { .on_hangup = dm_on_hangup };

SWITCH_STANDARD_APP(diameter_on_hangup_function)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	const char *old = switch_channel_get_variable(channel, DM_HANGUP_VAR);

	if (zstr(data) || strchr(data, '|')) {
		local_error(channel, "LOCAL_BAD_REQUEST", "usage: app=<name> command=<name> [set:<var>=<val>]");
		return;
	}
	if (zstr(old)) switch_channel_add_state_handler(channel, &dm_hangup_handler);
	switch_channel_set_variable_printf(channel, DM_HANGUP_VAR, "%s%s%s", zstr(old) ? "" : old, zstr(old) ? "" : "|", data);
}

/* Inbound requests whose command has answer-timeout-ms wait here for
 * `diameter answer id=<N> result=<NAME>`; on timeout the configured
 * answer-result (default DIAMETER_SUCCESS) is used. */
typedef struct dm_pending {
	uint64_t id;
	int answered;
	char result[64];
	pthread_cond_t cond;
	struct dm_pending *next;
} dm_pending_t;

static dm_pending_t *pending_head;
static uint64_t pending_seq;
static pthread_mutex_t pending_mu = PTHREAD_MUTEX_INITIALIZER;

static dm_pending_t *pending_add(void)
{
	dm_pending_t *p = calloc(1, sizeof(*p));
	switch_assert(p);
	pthread_cond_init(&p->cond, NULL);
	pthread_mutex_lock(&pending_mu);
	p->id = ++pending_seq;
	p->next = pending_head;
	pending_head = p;
	pthread_mutex_unlock(&pending_mu);
	return p;
}

/* waits up to timeout_ms; returns 1 and fills result if answered. Unlinks and frees p. */
static int pending_wait_free(dm_pending_t *p, uint32_t timeout_ms, char *result, size_t rlen)
{
	struct timespec ts;
	uint64_t ns;
	dm_pending_t **pp;
	int answered;

	clock_gettime(CLOCK_REALTIME, &ts);
	ns = (uint64_t)ts.tv_nsec + (uint64_t)timeout_ms * 1000000ULL;
	ts.tv_sec += ns / 1000000000ULL;
	ts.tv_nsec = ns % 1000000000ULL;

	pthread_mutex_lock(&pending_mu);
	while (!p->answered) {
		if (pthread_cond_timedwait(&p->cond, &pending_mu, &ts) == ETIMEDOUT) break;
	}
	answered = p->answered;
	if (answered) snprintf(result, rlen, "%s", p->result);
	for (pp = &pending_head; *pp; pp = &(*pp)->next) {
		if (*pp == p) { *pp = p->next; break; }
	}
	pthread_mutex_unlock(&pending_mu);
	pthread_cond_destroy(&p->cond);
	free(p);
	return answered;
}

static int pending_answer(uint64_t id, const char *result)
{
	dm_pending_t *p;
	int rc = -1;

	pthread_mutex_lock(&pending_mu);
	for (p = pending_head; p; p = p->next) {
		if (p->id == id && !p->answered) {
			snprintf(p->result, sizeof(p->result), "%s", result);
			p->answered = 1;
			pthread_cond_signal(&p->cond);
			rc = 0;
			break;
		}
	}
	pthread_mutex_unlock(&pending_mu);
	return rc;
}

/* Turns *msg (a request) into its answer carrying `result`. 0 ok; on failure *msg is freed/NULL. */
static int add_u32(msg_or_avp *parent, const char *name, uint32_t v)
{
	struct dict_object *d = NULL;
	struct avp *a = NULL;
	union avp_value val;

	memset(&val, 0, sizeof(val));
	val.u32 = v;
	if (fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME, (void *)name, &d, ENOENT) ||
		fd_msg_avp_new(d, 0, &a)) return -1;
	if (fd_msg_avp_setvalue(a, &val) || fd_msg_avp_add(parent, MSG_BRW_LAST_CHILD, a)) {
		fd_msg_free(a);
		return -1;
	}
	return 0;
}

/* "exp:<vendor>:<code>" (e.g. exp:10415:5001): answer with a grouped Experimental-Result
 * instead of a Result-Code. 0 ok, -1 bad syntax/stack error. */
static int set_experimental_result(struct msg *ans, const char *spec)
{
	uint64_t vendor, code;
	char *colon, buf[64];
	struct dict_object *d = NULL;
	struct avp *er = NULL;

	snprintf(buf, sizeof(buf), "%s", spec + 4);
	if (!(colon = strchr(buf, ':'))) return -1;
	*colon++ = '\0';
	if (dm_parse_u64(buf, &vendor, UINT32_MAX) || dm_parse_u64(colon, &code, UINT32_MAX)) return -1;
	if (fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME, "Experimental-Result", &d, ENOENT) ||
		fd_msg_avp_new(d, 0, &er)) return -1;
	if (add_u32(er, "Vendor-Id", (uint32_t)vendor) || add_u32(er, "Experimental-Result-Code", (uint32_t)code) ||
		fd_msg_avp_add(ans, MSG_BRW_LAST_CHILD, er)) {
		fd_msg_free(er);
		return -1;
	}
	return 0;
}

static int make_answer(struct msg **msg, const char *result)
{
	if (fd_msg_new_answer_from_req(fd_g_config->cnf_dict, msg, 0) != 0) {
		fd_msg_free(*msg);
		*msg = NULL;
		return -1;
	}
	if (!strncasecmp(result, "exp:", 4)) {
		if (set_experimental_result(*msg, result) == 0) return 0;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "diameter: bad answer-result '%s' (want exp:<vendor>:<code>), using DIAMETER_UNABLE_TO_COMPLY\n", result);
		result = "DIAMETER_UNABLE_TO_COMPLY";
	}
	if (fd_msg_rescode_set(*msg, (char *)result, NULL, NULL, 1) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "diameter: unknown answer-result '%s', using DIAMETER_UNABLE_TO_COMPLY\n", result);
		fd_msg_rescode_set(*msg, "DIAMETER_UNABLE_TO_COMPLY", NULL, NULL, 1);
	}
	return 0;
}

/* Takes ownership of extra (cloned <answer> AVP template, may be NULL): adds its const AVPs. */
static int dm_make_answer(struct msg **msg, const char *result, dm_avp_tmpl_t *extra)
{
	int rc = make_answer(msg, result);
	if (rc == 0 && extra && dm_codec_encode_avps(extra, *msg) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "diameter: cannot add <answer> AVPs\n");
	}
	dm_avp_list_free(extra);
	return rc;
}

typedef struct dm_async {
	struct msg *req;
	dm_avp_tmpl_t *extra;
	dm_pending_t *pend;
	uint32_t wait_ms;
	char result[64];
	pthread_t th;
	int done;                  /* set by the worker as its last act, under async_mu */
	struct dm_async *next;
} dm_async_t;

/* Workers are joinable, never detached: shutdown joins them, so no thread is still running
 * module code when the .so is dlclosed. Finished ones are reaped on the next spawn. */
static dm_async_t *async_list;
static pthread_mutex_t async_mu = PTHREAD_MUTEX_INITIALIZER;

static void async_reap(int all)
{
	dm_async_t **pp, *w;
	for (;;) {
		w = NULL;
		pthread_mutex_lock(&async_mu);
		for (pp = &async_list; *pp; pp = &(*pp)->next) {
			if (all || (*pp)->done) { w = *pp; *pp = w->next; break; }
		}
		pthread_mutex_unlock(&async_mu);
		if (!w) return;
		pthread_join(w->th, NULL);
		free(w);
	}
}

static void *dm_answer_worker(void *arg)
{
	dm_async_t *w = arg;
	struct msg *m = w->req;

	pending_wait_free(w->pend, w->wait_ms, w->result, sizeof(w->result));   /* keeps default on timeout */
	if (dm_make_answer(&m, w->result, w->extra) == 0 && fd_msg_send(&m, NULL, NULL) != 0) {
		fd_msg_free(m);
	}
	pthread_mutex_lock(&async_mu);
	w->done = 1;
	pthread_mutex_unlock(&async_mu);
	return NULL;
}

/* Takes ownership of *msg on success (sets it NULL). */
static int dm_answer_async(struct msg **msg, dm_pending_t *pend, uint32_t wait_ms, const char *result, dm_avp_tmpl_t *extra)
{
	dm_async_t *w;

	async_reap(0);
	if (!(w = calloc(1, sizeof(*w)))) return -1;
	w->req = *msg; w->extra = extra; w->pend = pend; w->wait_ms = wait_ms;
	snprintf(w->result, sizeof(w->result), "%s", result);
	pthread_mutex_lock(&async_mu);
	w->next = async_list;
	async_list = w;
	pthread_mutex_unlock(&async_mu);
	if (pthread_create(&w->th, NULL, dm_answer_worker, w) != 0) {
		dm_async_t **pp;
		pthread_mutex_lock(&async_mu);
		for (pp = &async_list; *pp; pp = &(*pp)->next) if (*pp == w) { *pp = w->next; break; }
		pthread_mutex_unlock(&async_mu);
		free(w);
		return -1;
	}
	*msg = NULL;
	return 0;
}

/* freeDiameter dispatch thread: fire diameter::request, answer 2001 (or the
 * command's answer-result, or whatever a script sends via `diameter answer`).
 * One handler per application id, registered once and never unregistered on
 * reload: the callback looks the app/command up under the config read lock and
 * drops the lock before waiting, so reload can never deadlock against it and
 * there is no window without a handler. */
static int dm_server_cb(struct msg **msg, struct avp *avp, struct session *sess,
						void *opaque, enum disp_action *act)
{
	switch_event_t *ev = NULL;
	struct msg_hdr *hdr = NULL;
	dm_application_t *a;
	dm_command_t *c;
	char result[64] = "DIAMETER_COMMAND_UNSUPPORTED";   /* unconfigured commands: 3001, no event */
	uint32_t wait_ms = 0;
	int configured = 0;
	dm_pending_t *pend = NULL;
	dm_avp_tmpl_t *extra = NULL;

	(void)avp; (void)sess; (void)opaque;
	if (fd_msg_hdr(*msg, &hdr) != 0 || !hdr || !(hdr->msg_flags & CMD_FLAG_REQUEST)) {   /* only answer requests */
		*act = DISP_ACT_CONT;
		return 0;
	}

	switch_thread_rwlock_rdlock(globals.cfg_rwlock);
	for (a = globals.cfg ? globals.cfg->apps : NULL; a; a = a->next) {
		if (a->id != hdr->msg_appl) continue;
		for (c = a->commands; c; c = c->next) {
			if (c->code != hdr->msg_code || c->avps) continue;   /* commands with <avp> children are outbound templates */
			configured = 1;
			snprintf(result, sizeof(result), "%s", c->answer_result ? c->answer_result : "DIAMETER_SUCCESS");
			wait_ms = c->answer_timeout_ms;
			extra = dm_avp_list_clone(c->answer_avps);   /* config may be reloaded before we answer */
			break;
		}
		break;
	}
	switch_thread_rwlock_unlock(globals.cfg_rwlock);

	if (configured) {
		dm_cache_flush_app(hdr->msg_appl);      /* PNR etc.: cached answers for this app may be stale */
		if (wait_ms) pend = pending_add();      /* must exist before the event can be seen */
		if (switch_event_create_subclass(&ev, SWITCH_EVENT_CUSTOM, "diameter::request") == SWITCH_STATUS_SUCCESS) {
			char buf[32];
			snprintf(buf, sizeof(buf), "%u", hdr->msg_code);
			switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "DM-Command-Code", buf);
			snprintf(buf, sizeof(buf), "%u", hdr->msg_appl);
			switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "DM-Application-Id", buf);
			if (pend) {
				snprintf(buf, sizeof(buf), "%" PRIu64, pend->id);
				switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "DM-Request-Id", buf);
			}
			dm_codec_decode(*msg, ev);
			switch_event_fire(&ev);
		}
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
						  "diameter: inbound request app %u cmd %u -> fired diameter::request\n",
						  hdr->msg_appl, hdr->msg_code);
		if (pend) {
			/* don't park a freeDiameter dispatch thread (they also deliver answers to our own
			 * requests): hand the request to a worker, which sends the answer itself */
			if (dm_answer_async(msg, pend, wait_ms, result, extra) == 0) {
				*act = DISP_ACT_CONT;   /* *msg == NULL: handled, worker answers */
				return 0;
			}
			pending_wait_free(pend, 0, result, sizeof(result));   /* no worker: answer with the default */
		}
	}

	if (dm_make_answer(msg, result, extra) != 0) {
		*act = DISP_ACT_CONT;
		return 0;
	}
	*act = DISP_ACT_SEND;
	return 0;
}

/* one dispatch handler per application id, kept for the life of the module */
static struct dm_handler {
	uint32_t app_id;
	struct disp_hdl *hdl;
	struct dm_handler *next;
} *handlers;

static void dm_server_register(dm_config_t *cfg)
{
	dm_application_t *a;
	for (a = cfg->apps; a; a = a->next) {
		struct dm_handler *h;
		struct disp_when when;
		for (h = handlers; h; h = h->next) if (h->app_id == a->id) break;
		if (h) continue;
		h = calloc(1, sizeof(*h));
		switch_assert(h);
		memset(&when, 0, sizeof(when));
		when.app = a->dict_app;
		if (fd_disp_register(dm_server_cb, DISP_HOW_APPID, &when, NULL, &h->hdl) != 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "diameter: cannot register dispatch for app %s\n", a->name);
			free(h);
			continue;
		}
		h->app_id = a->id;
		h->next = handlers;
		handlers = h;
	}
}

static void dm_server_unregister_all(void)
{
	while (handlers) {
		struct dm_handler *h = handlers;
		handlers = h->next;
		if (h->hdl) fd_disp_unregister(&h->hdl, NULL);
		free(h);
	}
}

SWITCH_STANDARD_API(diameter_api_function)
{
	char *mydata, *argv[24] = { 0 };
	int argc;

	if (zstr(cmd)) {
		stream->write_function(stream, "-ERR usage: diameter status|reload|request|answer ...\n");
		return SWITCH_STATUS_SUCCESS;
	}
	mydata = strdup(cmd);
	{
		/* FreeSWITCH idiom: "^^<c>" first picks <c> as the separator, so avp: values may hold spaces:
		 *   diameter ^^| request|app=Sh|command=PUR|avp:user_data=<a b/> */
		char delim = ' ', *args = mydata;
		if (!strncmp(mydata, "^^", 2) && mydata[2]) { delim = mydata[2]; args = mydata + 3; }
		argc = switch_separate_string(args, delim, argv, (sizeof(argv) / sizeof(argv[0])));
	}
	if (argc == (int)(sizeof(argv) / sizeof(argv[0]))) {
		stream->write_function(stream, "-ERR too many arguments (max %d)\n", (int)(sizeof(argv) / sizeof(argv[0])) - 1);
		goto done;
	}

	if (argc < 1 || !argv[0]) {      /* whitespace-only input */
		stream->write_function(stream, "-ERR usage: diameter status|reload|request|answer ...\n");
		goto done;
	}
	if (!strcasecmp(argv[0], "status")) {
		dm_application_t *a;
		switch_thread_rwlock_rdlock(globals.cfg_rwlock);
		stream->write_function(stream, "freeDiameter: %s (identity %s)\n",
							   globals.fd_started ? "running" : "stopped", fd_g_config->cnf_diamid);
		for (a = globals.cfg->apps; a; a = a->next) {
			dm_command_t *m;
			stream->write_function(stream, "application %s (id %u, dest-realm %s):", a->name, a->id, a->dest_realm);
			for (m = a->commands; m; m = m->next) {
				stream->write_function(stream, " %s(%u)", m->name, m->code);
			}
			stream->write_function(stream, "\n");
		}
		switch_thread_rwlock_unlock(globals.cfg_rwlock);
		{
			struct fd_list *l;
			pthread_rwlock_rdlock(&fd_g_peers_rw);
			for (l = fd_g_peers.next; l != &fd_g_peers; l = l->next) {
				struct peer_hdr *ph = (struct peer_hdr *)l;
				stream->write_function(stream, "peer %s: %s\n", ph->info.pi_diamid, STATE_STR(fd_peer_get_state(ph)));
			}
			pthread_rwlock_unlock(&fd_g_peers_rw);
		}
	} else if (!strcasecmp(argv[0], "reload")) {
		dm_config_t *ncfg = NULL, *old;
		switch_thread_rwlock_wrlock(globals.cfg_rwlock);
		ncfg = dm_config_load();
		if (!ncfg) {
			switch_thread_rwlock_unlock(globals.cfg_rwlock);
			stream->write_function(stream, "-ERR reload failed, kept previous config\n");
			goto done;
		}
		old = globals.cfg;
		{
			dm_application_t *na, *oa;
			for (na = ncfg->apps; na; na = na->next) {
				for (oa = old ? old->apps : NULL; oa; oa = oa->next) if (oa->id == na->id) break;
				if (!oa) switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"diameter: reload added application %s (id %u); already-connected peers learn it only at the next "
					"capabilities exchange, so reconnect the peers (or restart FreeSWITCH) before using it\n", na->name, na->id);
			}
		}
		globals.cfg = ncfg;
		dm_log_avp_values = ncfg->log_avp_values;
		dm_server_register(ncfg);       /* only adds handlers for app ids not yet registered */
		switch_thread_rwlock_unlock(globals.cfg_rwlock);
		dm_config_free(old);
		stream->write_function(stream, "+OK reloaded\n");
	} else if (!strcasecmp(argv[0], "request")) {
		const char *app_name = NULL, *cmd_name = NULL, *uuid = NULL;
		uint32_t timeout = 0;
		switch_event_t *overrides = NULL;
		switch_core_session_t *psession = NULL;
		switch_channel_t *channel = NULL;
		dm_application_t *app;
		dm_command_t *dcmd;
		struct msg *m = NULL;
		char *err = NULL;
		dm_transaction_t *tx;
		int i;

		switch_event_create_plain(&overrides, SWITCH_EVENT_CHANNEL_DATA);
		for (i = 1; i < argc; i++) {
			char *eq = strchr(argv[i], '=');
			if (!eq) continue;
			*eq++ = '\0';
			if (!strcasecmp(argv[i], "app")) app_name = eq;
			else if (!strcasecmp(argv[i], "command")) cmd_name = eq;
			else if (!strcasecmp(argv[i], "uuid")) uuid = eq;
			else if (!strcasecmp(argv[i], "timeout")) timeout = (uint32_t)strtoul(eq, NULL, 10);
			else if (!strncasecmp(argv[i], "avp:", 4)) {
				switch_event_add_header_string(overrides, SWITCH_STACK_BOTTOM, argv[i] + 4, eq);
			}
		}
		if (uuid) {
			if (!(psession = switch_core_session_locate(uuid))) {
				stream->write_function(stream, "-ERR no such channel %s\n", uuid);
				goto req_done;
			}
			channel = switch_core_session_get_channel(psession);
		}

		switch_thread_rwlock_rdlock(globals.cfg_rwlock);
		app = app_name ? dm_config_find_app(globals.cfg, app_name) : NULL;
		dcmd = (app && cmd_name) ? dm_config_find_cmd(app, cmd_name) : NULL;
		if (!app || !dcmd) {
			switch_thread_rwlock_unlock(globals.cfg_rwlock);
			stream->write_function(stream, "-ERR LOCAL_BAD_REQUEST unknown app/command\n");
			goto req_done;
		}
		if (!timeout) timeout = globals.cfg->default_timeout_ms;
		if (timeout > DM_MAX_TIMEOUT_MS) timeout = DM_MAX_TIMEOUT_MS;
		if (globals.cfg->fail_fast && !peer_open_for(app->id)) {
			switch_thread_rwlock_unlock(globals.cfg_rwlock);
			stream->write_function(stream, "-ERR NO_PEER no Diameter peer in OPEN state\n");
			goto req_done;
		}
		if (dm_codec_encode(globals.cfg, app, dcmd, channel, overrides, &m, &err) != SWITCH_STATUS_SUCCESS) {
			switch_thread_rwlock_unlock(globals.cfg_rwlock);
			stream->write_function(stream, "-ERR %s %s\n",
								   (err && !strcmp(err, DM_ERR_INTERNAL)) ? "LOCAL_ENCODE_ERROR" : "LOCAL_MISSING_AVP", err ? err : "");
			switch_safe_free(err);
			goto req_done;
		}
		tx = dm_tx_send(&m, timeout, 0, uuid, app->name, dcmd->name);
		switch_thread_rwlock_unlock(globals.cfg_rwlock);
		dm_tx_wait(tx, timeout);
		/* +OK only when an answer arrived; TIMEOUT/SEND_FAILED are errors to ESL clients */
		stream->write_function(stream, "%s %s", strcmp(dm_tx_result(tx), "OK") ? "-ERR" : "+OK", dm_tx_result(tx));
		if (dm_tx_decoded(tx)) {
			switch_event_header_t *h;
			for (h = dm_tx_decoded(tx)->headers; h; h = h->next) {
				/* peer-supplied: a newline would forge extra response lines */
			char *v = strdup(h->value ? h->value : ""), *c;
			for (c = v; v && *c; c++) if (*c == '\r' || *c == '\n') *c = ' ';
			stream->write_function(stream, "\n%s: %s", h->name, v ? v : "");
			free(v);
			}
		}
		stream->write_function(stream, "\n");
		dm_tx_unref(tx);
req_done:
		if (psession) switch_core_session_rwunlock(psession);
		switch_event_destroy(&overrides);
	} else if (!strcasecmp(argv[0], "cache")) {
		if (argc > 1 && !strcasecmp(argv[1], "flush")) {
			dm_cache_flush_app(0);
			stream->write_function(stream, "+OK\n");
		} else {
			stream->write_function(stream, "%d cached answer(s)\n", dm_cache_count());
		}
	} else if (!strcasecmp(argv[0], "answer")) {
		/* diameter answer id=<DM-Request-Id> result=<DIAMETER_...> : reply to a pending inbound request */
		const char *rid = NULL, *res = NULL;
		uint64_t id = 0;
		int i;
		for (i = 1; i < argc; i++) {
			char *eq = strchr(argv[i], '=');
			if (!eq) continue;
			*eq++ = '\0';
			if (!strcasecmp(argv[i], "id")) rid = eq;
			else if (!strcasecmp(argv[i], "result")) res = eq;
		}
		if (zstr(rid) || zstr(res) || dm_parse_u64(rid, &id, UINT64_MAX)) {
			stream->write_function(stream, "-ERR usage: diameter answer id=<DM-Request-Id> result=<DIAMETER_SUCCESS|...>\n");
		} else if (pending_answer(id, res) != 0) {
			stream->write_function(stream, "-ERR no pending request %" PRIu64 " (expired or already answered)\n", id);
		} else {
			stream->write_function(stream, "+OK\n");
		}
	} else {
		stream->write_function(stream, "-ERR usage: diameter status|reload|request|answer ...\n");
	}
done:
	switch_safe_free(mydata);
	return SWITCH_STATUS_SUCCESS;
}

/* re-dlopen the shared object containing addr as RTLD_GLOBAL */
static void *dm_promote_global(void *addr)
{
	Dl_info info;
	return (dladdr(addr, &info) && info.dli_fname) ? dlopen(info.dli_fname, RTLD_NOW | RTLD_GLOBAL) : NULL;
}

/* freeDiameter's core keeps process-global state and cannot be initialised again after
 * fd_core_shutdown(), so a module unload followed by a load must not be attempted.
 * FreeSWITCH dlcloses the module on unload, so the marker lives in the process environment. */
#define DM_SHUTDOWN_ENV "MOD_DIAMETER_CORE_SHUT_DOWN"

SWITCH_MODULE_LOAD_FUNCTION(mod_diameter_load)
{
	char *fdconf;
	switch_application_interface_t *app_interface;
	switch_api_interface_t *api_interface;

	*module_interface = switch_loadable_module_create_module_interface(pool, modname);
	if (getenv(DM_SHUTDOWN_ENV)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "diameter: freeDiameter cannot be re-initialised after unload; restart FreeSWITCH\n");
		return SWITCH_STATUS_GENERR;
	}
	memset(&globals, 0, sizeof(globals));

	if (!(fdconf = dm_fdconf_path(pool))) {
		return SWITCH_STATUS_GENERR;
	}

	/* FreeSWITCH dlopen()s mod_diameter.so (and the libfdcore/libfdproto it links)
	 * RTLD_LOCAL. freeDiameter's dictionary .fdx extensions are unlinked plugins
	 * that resolve their fd_* symbols against the process-wide global scope, so
	 * without this they fail to dlopen with EINVAL. Re-dlopen with RTLD_GLOBAL to
	 * promote the already-loaded libs into that scope before touching fd_core. */
	/* resolve the libs' real paths from the symbols we linked against (no hard-coded SONAME) */
	if (!dm_promote_global((void *)fd_msg_new) || !dm_promote_global((void *)fd_core_initialize)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "diameter: cannot promote libfd* to global scope (%s); dictionary extensions may fail to load\n", dlerror());
	}

	if (fd_core_initialize() != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "diameter: fd_core_initialize failed\n");
		return SWITCH_STATUS_GENERR;
	}
	if (fd_core_parseconf(fdconf) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "diameter: fd_core_parseconf(%s) failed\n", fdconf);
		fd_core_shutdown();
		fd_core_wait_shutdown_complete();
		return SWITCH_STATUS_GENERR;
	}
	switch_thread_rwlock_create(&globals.cfg_rwlock, pool);
	if (!(globals.cfg = dm_config_load())) {
		fd_core_shutdown();
		fd_core_wait_shutdown_complete();
		return SWITCH_STATUS_GENERR;
	}
	dm_log_avp_values = globals.cfg->log_avp_values;
	dm_server_register(globals.cfg);
	if (fd_core_start() != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "diameter: fd_core_start failed\n");
		fd_core_shutdown();
		fd_core_wait_shutdown_complete();
		return SWITCH_STATUS_GENERR;
	}
	globals.fd_started = 1;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "diameter: freeDiameter core started (identity %s)\n", fd_g_config->cnf_diamid);

	switch_event_reserve_subclass("diameter::answer");
	switch_event_reserve_subclass("diameter::request");
	SWITCH_ADD_APP(app_interface, "diameter_request", "Send a Diameter request",
				   "Send a Diameter request built from diameter.conf templates and channel variables",
				   diameter_request_function,
				   "app=<name> command=<name> [timeout=<ms>] [fire-and-forget=true]", SAF_SUPPORT_NOMEDIA);
	SWITCH_ADD_APP(app_interface, "diameter_on_hangup", "Send a Diameter request at hangup",
				   "Queue a fire-and-forget Diameter request (e.g. CCR-T / ACR-Stop) to be sent when the channel hangs up",
				   diameter_on_hangup_function,
				   "app=<name> command=<name> [timeout=<ms>] [set:<var>=<val> ...]", SAF_SUPPORT_NOMEDIA);
	SWITCH_ADD_API(api_interface, "diameter", "Diameter API",
				   diameter_api_function, "status|reload|request app=<A> command=<C> [uuid=<u>] [avp:<var>=<val>]");

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_diameter_shutdown)
{
	if (globals.fd_started) {
		/* unregister dispatch handlers while the core is still alive (core teardown
		 * frees its dispatch lists). No cfg lock: unregister waits for in-flight
		 * callbacks, which take the read lock. */
		dm_server_unregister_all();
		async_reap(1);   /* join workers: they send their answers while the core is still up */
		fd_core_shutdown();
		fd_core_wait_shutdown_complete();
		setenv(DM_SHUTDOWN_ENV, "1", 1);
	}
	dm_cache_flush_app(0);
	dm_config_free(globals.cfg);
	globals.cfg = NULL;
	switch_event_free_subclass("diameter::answer");
	switch_event_free_subclass("diameter::request");
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "diameter: shutdown complete\n");
	return SWITCH_STATUS_SUCCESS;
}
