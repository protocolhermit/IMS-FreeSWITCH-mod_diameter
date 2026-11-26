#ifndef DM_CODEC_H
#define DM_CODEC_H

#include <switch.h>
#include <freeDiameter/freeDiameter-host.h>
#include <freeDiameter/libfdcore.h>
#include "dm_config.h"

/* err_detail value when encoding fails for a non-template reason (stack error) */
#define DM_ERR_INTERNAL "freediameter-internal"

/* Builds a new request from the command template. Values: overrides event header
 * first (may be NULL), then channel variable (channel may be NULL).
 * On SWITCH_STATUS_FALSE with *err_detail set: missing mandatory AVP;
 * *err_detail is malloc'd (caller frees). */
switch_status_t dm_codec_encode(dm_config_t *cfg, dm_application_t *app, dm_command_t *cmd,
								switch_channel_t *channel, switch_event_t *overrides,
								struct msg **out, char **err_detail);

/* Adds the AVPs of a const-only template list (no channel/variables) to parent. */
switch_status_t dm_codec_encode_avps(dm_avp_tmpl_t *list, msg_or_avp *parent);

/* Flattens every AVP of msg into ev as headers named "AVP-<Name>",
 * nested as "AVP-<Parent>_<Child>", repeats suffixed "_2", "_3", ... */
switch_status_t dm_codec_decode(struct msg *m, switch_event_t *ev);

#endif /* DM_CODEC_H */
