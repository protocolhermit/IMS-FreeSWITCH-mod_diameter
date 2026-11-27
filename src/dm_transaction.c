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

#include "dm_transaction.h"
#include "dm_codec.h"
#include <pthread.h>

volatile int dm_log_avp_values;   /* set from diameter.conf log-avp-values */

struct dm_transaction {
	pthread_mutex_t mu;
	pthread_cond_t cond;
	int refs;
	int done;
	int faf;
	char result[16];
	switch_event_t *decoded;
	char *uuid;
	char *app_name;
	char *cmd_name;
};

static dm_transaction_t *tx_alloc(int faf, const char *uuid, const char *app_name, const char *cmd_name)
{
	dm_transaction_t *tx = calloc(1, sizeof(*tx));
	switch_assert(tx);
	pthread_mutex_init(&tx->mu, NULL);
	pthread_cond_init(&tx->cond, NULL);
	tx->refs = 2;                    /* callback ref + caller ref (fire-and-forget callers just unref) */
	tx->faf = faf;
	tx->uuid = uuid ? strdup(uuid) : NULL;
	tx->app_name = strdup(app_name);
	tx->cmd_name = strdup(cmd_name);
	return tx;
}

void dm_tx_unref(dm_transaction_t *tx)
{
	int refs;
	pthread_mutex_lock(&tx->mu);
	refs = --tx->refs;
	pthread_mutex_unlock(&tx->mu);
	if (refs > 0) return;
	if (tx->decoded) switch_event_destroy(&tx->decoded);
	pthread_mutex_destroy(&tx->mu);
	pthread_cond_destroy(&tx->cond);
	switch_safe_free(tx->uuid);
	switch_safe_free(tx->app_name);
	switch_safe_free(tx->cmd_name);
	free(tx);
}

/* Called exactly once per transaction from a freeDiameter thread (answer or
 * expiry), or from dm_tx_send on dispatch failure. Decodes, fires the ESL
 * event, stores results, signals the waiter, drops the callback ref. */
static void tx_finish(dm_transaction_t *tx, const char *result, struct msg *answer)
{
	switch_event_t *ev = NULL;

	if (switch_event_create_subclass(&ev, SWITCH_EVENT_CUSTOM, "diameter::answer") == SWITCH_STATUS_SUCCESS) {
		const char *rc;
		switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "DM-Result", result);
		switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "DM-Application", tx->app_name);
		switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "DM-Command", tx->cmd_name);
		if (tx->uuid) switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "DM-Channel-UUID", tx->uuid);
		if (answer) dm_codec_decode(answer, ev);
		rc = switch_event_get_header(ev, "AVP-Result-Code");
		if (!rc) rc = switch_event_get_header(ev, "AVP-Experimental-Result_Experimental-Result-Code");
		if (rc) switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "DM-Result-Code", rc);
	}

	pthread_mutex_lock(&tx->mu);
	if (tx->done) {                   /* waiter's safety timeout beat us; drop everything */
		pthread_mutex_unlock(&tx->mu);
		/* the caller gave up, but the answer is real (e.g. a late CCA-T): still
		 * let event listeners see it */
		if (ev) switch_event_fire(&ev);
		dm_tx_unref(tx);
		return;
	}
	snprintf(tx->result, sizeof(tx->result), "%s", result);
	tx->decoded = ev;
	tx->done = 1;
	pthread_cond_signal(&tx->cond);
	pthread_mutex_unlock(&tx->mu);

	if (tx->decoded) {
		switch_event_t *dup = NULL;
		switch_event_header_t *h;
		if (switch_event_dup(&dup, tx->decoded) == SWITCH_STATUS_SUCCESS) {
			switch_event_fire(&dup);
		}
		for (h = tx->decoded->headers; h; h = h->next) {
			/* values can be subscriber data (MSISDN, User-Data): names only unless log-avp-values */
			if (dm_log_avp_values) switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "diameter: decoded %s=%s\n", h->name, h->value);
			else switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "diameter: decoded %s\n", h->name);
		}
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "diameter: %s %s -> %s (event fired)\n", tx->app_name, tx->cmd_name, result);
	dm_tx_unref(tx);
}

static void tx_anscb(void *data, struct msg **msg)
{
	dm_transaction_t *tx = data;
	tx_finish(tx, "OK", (msg && *msg) ? *msg : NULL);
	if (msg && *msg) {
		fd_msg_free(*msg);
		*msg = NULL;
	}
}

static void tx_expirecb(void *data, DiamId_t to, size_t tolen, struct msg **req)
{
	dm_transaction_t *tx = data;
	(void)to; (void)tolen;
	tx_finish(tx, "TIMEOUT", NULL);
	if (req && *req) {
		fd_msg_free(*req);
		*req = NULL;
	}
}

dm_transaction_t *dm_tx_send(struct msg **pmsg, uint32_t timeout_ms, int fire_and_forget,
							 const char *uuid, const char *app_name, const char *cmd_name)
{
	dm_transaction_t *tx = tx_alloc(fire_and_forget, uuid, app_name, cmd_name);
	struct timespec ts;
	uint64_t ns;

	clock_gettime(CLOCK_REALTIME, &ts);
	ns = (uint64_t)ts.tv_nsec + (uint64_t)timeout_ms * 1000000ULL;
	ts.tv_sec += ns / 1000000000ULL;
	ts.tv_nsec = ns % 1000000000ULL;

	if (fd_msg_send_timeout(pmsg, tx_anscb, tx, tx_expirecb, &ts) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "diameter: fd_msg_send_timeout failed for %s %s\n", app_name, cmd_name);
		if (*pmsg) {
			fd_msg_free(*pmsg);
			*pmsg = NULL;
		}
		if (fire_and_forget) {
			dm_tx_unref(tx);              /* only ref; destroys */
			return NULL;
		}
		pthread_mutex_lock(&tx->mu);
		snprintf(tx->result, sizeof(tx->result), "SEND_FAILED");
		tx->done = 1;
		tx->refs--;                       /* callback will never fire */
		pthread_mutex_unlock(&tx->mu);
		return tx;
	}
	return tx;
}

void dm_tx_wait(dm_transaction_t *tx, uint32_t timeout_ms)
{
	struct timespec ts;
	uint64_t ns;

	/* ponytail: +2s safety net over freeDiameter's own expiry; the expirecb
	 * should always fire first, this only guards a misbehaving stack */
	clock_gettime(CLOCK_REALTIME, &ts);
	ns = (uint64_t)ts.tv_nsec + ((uint64_t)timeout_ms + 2000ULL) * 1000000ULL;
	ts.tv_sec += ns / 1000000000ULL;
	ts.tv_nsec = ns % 1000000000ULL;

	pthread_mutex_lock(&tx->mu);
	while (!tx->done) {
		if (pthread_cond_timedwait(&tx->cond, &tx->mu, &ts) == ETIMEDOUT) break;
	}
	if (!tx->done) {
		snprintf(tx->result, sizeof(tx->result), "TIMEOUT");
		tx->done = 1;
	}
	pthread_mutex_unlock(&tx->mu);
}

/* These accessors must only be called after dm_tx_wait() returns.
 * dm_tx_wait()'s pthread_mutex_unlock provides the happens-before edge
 * that makes these lock-free reads safe. */
const char *dm_tx_result(dm_transaction_t *tx)
{
	return tx->result;
}

switch_event_t *dm_tx_decoded(dm_transaction_t *tx)
{
	return tx->decoded;
}
