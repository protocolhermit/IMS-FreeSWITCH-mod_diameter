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

#ifndef DM_TRANSACTION_H
#define DM_TRANSACTION_H

#include <switch.h>
#include <freeDiameter/freeDiameter-host.h>
#include <freeDiameter/libfdcore.h>

typedef struct dm_transaction dm_transaction_t;

/* Consumes *pmsg in every case (sent, or freed on failure).
 * Returns NULL only if a fire_and_forget send failed. Otherwise returns a tx: fire_and_forget
 * callers just dm_tx_unref() it (results only via the ESL event); others dm_tx_wait(), read
 * results, then dm_tx_unref(). */
dm_transaction_t *dm_tx_send(struct msg **pmsg, uint32_t timeout_ms, int fire_and_forget,
							 const char *uuid, const char *app_name, const char *cmd_name);
void dm_tx_wait(dm_transaction_t *tx, uint32_t timeout_ms);
const char *dm_tx_result(dm_transaction_t *tx);       /* "OK"|"TIMEOUT"|"SEND_FAILED" */
switch_event_t *dm_tx_decoded(dm_transaction_t *tx);  /* NULL unless OK; owned by tx */
void dm_tx_unref(dm_transaction_t *tx);

extern volatile int dm_log_avp_values;

#endif /* DM_TRANSACTION_H */
