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
