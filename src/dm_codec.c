#include "dm_codec.h"
#include "dm_num.h"
#include <inttypes.h>
#include <errno.h>

static int set_os_value(struct avp *avp, const char *s)
{
	union avp_value val;
	memset(&val, 0, sizeof(val));
	val.os.data = (uint8_t *)s;      /* fd_msg_avp_setvalue copies the buffer */
	val.os.len = strlen(s);
	return fd_msg_avp_setvalue(avp, &val);
}

static int add_os_avp(msg_or_avp *parent, struct dict_object *model, const char *s)
{
	struct avp *avp = NULL;
	if (fd_msg_avp_new(model, 0, &avp) != 0) return -1;
	if (set_os_value(avp, s) != 0 || fd_msg_avp_add(parent, MSG_BRW_LAST_CHILD, avp) != 0) {
		fd_msg_free(avp);
		return -1;
	}
	return 0;
}

static int add_u32_avp(msg_or_avp *parent, struct dict_object *model, uint32_t u)
{
	struct avp *avp = NULL;
	union avp_value val;
	memset(&val, 0, sizeof(val));
	val.u32 = u;
	if (fd_msg_avp_new(model, 0, &avp) != 0) return -1;
	if (fd_msg_avp_setvalue(avp, &val) != 0 || fd_msg_avp_add(parent, MSG_BRW_LAST_CHILD, avp) != 0) {
		fd_msg_free(avp);
		return -1;
	}
	return 0;
}

static const char *lookup_value(dm_avp_tmpl_t *t, switch_channel_t *channel, switch_event_t *overrides)
{
	const char *v = NULL;
	if (t->source == DM_SRC_CONST) return t->value;
	if (t->source != DM_SRC_VAR) return NULL;
	if (overrides) v = switch_event_get_header(overrides, t->value);
	if (!v && channel) v = switch_channel_get_variable(channel, t->value);
	return v;
}

static switch_status_t encode_list(dm_avp_tmpl_t *list, msg_or_avp *parent,
								   switch_channel_t *channel, switch_event_t *overrides,
								   int *added, char **err)
{
	dm_avp_tmpl_t *t;

	for (t = list; t; t = t->next) {
		struct avp *avp = NULL;

		if (t->children) {
			int child_added = 0;
			if (fd_msg_avp_new(t->dict_avp, 0, &avp) != 0) goto fderr;
			if (encode_list(t->children, avp, channel, overrides, &child_added, err) != SWITCH_STATUS_SUCCESS) {
				fd_msg_free(avp);
				return SWITCH_STATUS_FALSE;
			}
			if (!child_added) {
				fd_msg_free(avp);
				if (t->mandatory) {
					*err = strdup(t->name);
					return SWITCH_STATUS_FALSE;
				}
				continue;
			}
			if (fd_msg_avp_add(parent, MSG_BRW_LAST_CHILD, avp) != 0) {
				fd_msg_free(avp);
				goto fderr;
			}
			(*added)++;
		} else {
			const char *v = lookup_value(t, channel, overrides);
			union avp_value val;

			if (!v) {
				if (t->mandatory) {
					*err = strdup(t->name);
					return SWITCH_STATUS_FALSE;
				}
				continue;
			}
			memset(&val, 0, sizeof(val));
			{
				char *end = NULL;
				int64_t sv = 0;
				uint64_t uv = 0;
				int bad = 0;
				errno = 0;
				/* numeric types: reject empty/junk/out-of-range/negative-unsigned instead of
				 * silently sending a wrapped value (see dm_num.h) */
				switch (t->basetype) {
				case AVP_TYPE_OCTETSTRING: val.os.data = (uint8_t *)v; val.os.len = strlen(v); break;
				case AVP_TYPE_INTEGER32:   bad = dm_parse_i64(v, &sv, INT32_MIN, INT32_MAX); val.i32 = (int32_t)sv; break;
				case AVP_TYPE_INTEGER64:   bad = dm_parse_i64(v, &sv, INT64_MIN, INT64_MAX); val.i64 = sv; break;
				case AVP_TYPE_UNSIGNED32:  bad = dm_parse_u64(v, &uv, UINT32_MAX); val.u32 = (uint32_t)uv; break;
				case AVP_TYPE_UNSIGNED64:  bad = dm_parse_u64(v, &uv, UINT64_MAX); val.u64 = uv; break;
				case AVP_TYPE_FLOAT32:     val.f32 = strtof(v, &end); break;
				case AVP_TYPE_FLOAT64:     val.f64 = strtod(v, &end); break;
				default: continue;
				}
				if (bad || (end && (end == v || *end != '\0' || errno == ERANGE))) {
					*err = strdup(t->name);
					return SWITCH_STATUS_FALSE;
				}
			}
			if (fd_msg_avp_new(t->dict_avp, 0, &avp) != 0) goto fderr;
			if (fd_msg_avp_setvalue(avp, &val) != 0 ||
				fd_msg_avp_add(parent, MSG_BRW_LAST_CHILD, avp) != 0) {
				fd_msg_free(avp);
				goto fderr;
			}
			(*added)++;
		}
	}
	return SWITCH_STATUS_SUCCESS;

fderr:
	*err = strdup(DM_ERR_INTERNAL);
	return SWITCH_STATUS_FALSE;
}

switch_status_t dm_codec_encode(dm_config_t *cfg, dm_application_t *app, dm_command_t *cmd,
								switch_channel_t *channel, switch_event_t *overrides,
								struct msg **out, char **err_detail)
{
	struct msg *m = NULL;
	struct msg_hdr *hdr = NULL;
	int added = 0;

	*err_detail = NULL;
	if (fd_msg_new(cmd->dict_cmd_req, MSGFL_ALLOC_ETEID, &m) != 0) {
		*err_detail = strdup(DM_ERR_INTERNAL);
		return SWITCH_STATUS_FALSE;
	}
	fd_msg_hdr(m, &hdr);
	hdr->msg_appl = app->id;
	{
		/* Session-Id: caller may pin it via the diameter_session_id override
		 * header or channel variable (RFC 4006 CCR-I/U/T continuity needs one
		 * Session-Id across the whole charging session — answers mirror it
		 * back as diameter_avp_Session-Id, so scripts can carry it forward).
		 * Otherwise generate a fresh one. */
		const char *sid = NULL;
		if (overrides) sid = switch_event_get_header(overrides, "diameter_session_id");
		if (!sid && channel) sid = switch_channel_get_variable(channel, "diameter_session_id");
		if (!zstr(sid)) {
			if (add_os_avp(m, cfg->cache.session_id, sid) != 0) goto fail;
		} else {
			if (fd_msg_new_session(m, NULL, 0) != 0) goto fail;
		}
	}
	if (fd_msg_add_origin(m, 0) != 0) goto fail;
	if (add_os_avp(m, cfg->cache.dest_realm, app->dest_realm) != 0) goto fail;

	if (app->vendor_id) {
		struct avp *vsai = NULL;
		if (fd_msg_avp_new(cfg->cache.vendor_specific_app_id, 0, &vsai) != 0) goto fail;
		if (add_u32_avp(vsai, cfg->cache.vendor_id, app->vendor_id) != 0 ||
			add_u32_avp(vsai, cfg->cache.auth_app_id, app->id) != 0 ||
			fd_msg_avp_add(m, MSG_BRW_LAST_CHILD, vsai) != 0) {
			fd_msg_free(vsai);
			goto fail;
		}
	} else {
		if (add_u32_avp(m, app->acct ? cfg->cache.acct_app_id : cfg->cache.auth_app_id, app->id) != 0) goto fail;
	}

	if (encode_list(cmd->avps, m, channel, overrides, &added, err_detail) != SWITCH_STATUS_SUCCESS) {
		fd_msg_free(m);
		return SWITCH_STATUS_FALSE;
	}
	*out = m;
	return SWITCH_STATUS_SUCCESS;

fail:
	fd_msg_free(m);
	*err_detail = strdup(DM_ERR_INTERNAL);
	return SWITCH_STATUS_FALSE;
}

/* --- decoding ------------------------------------------------------- */

/* Adds "AVP-<flat>" (deduping repeats with _2, _3, ...); returns the final
 * flat name (without the AVP- prefix) in fname for use as a child prefix. */
static void add_avp_header(switch_event_t *ev, const char *flat, const char *value,
						   char *fname, size_t fname_len)
{
	char cand[512];
	int i;

	snprintf(cand, sizeof(cand), "AVP-%s", flat);
	for (i = 2; switch_event_get_header(ev, cand); i++) {
		snprintf(cand, sizeof(cand), "AVP-%s_%d", flat, i);
	}
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, cand, value);
	if (fname) snprintf(fname, fname_len, "%s", cand + 4);   /* strip "AVP-" */
}

#define DM_MAX_DEPTH 16   /* a peer can nest Grouped AVPs ~2M deep; don't recurse that far */

static void walk_avps(msg_or_avp *parent, const char *prefix, switch_event_t *ev, int depth)
{
	struct avp *a = NULL;

	fd_msg_browse(parent, MSG_BRW_FIRST_CHILD, &a, NULL);
	while (a) {
		struct avp_hdr *ah = NULL;
		struct dict_object *model = NULL;
		char flat[512];

		fd_msg_avp_hdr(a, &ah);
		fd_msg_model(a, &model);
		if (model) {
			struct dict_avp_data ad;
			fd_dict_getval(model, &ad);
			if (prefix) snprintf(flat, sizeof(flat), "%s_%s", prefix, ad.avp_name);
			else snprintf(flat, sizeof(flat), "%s", ad.avp_name);

			if (ad.avp_basetype == AVP_TYPE_GROUPED) {
				char fname[512];
				add_avp_header(ev, flat, "[grouped]", fname, sizeof(fname));
				if (depth >= DM_MAX_DEPTH) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "diameter: AVP %s nested deeper than %d levels, children skipped\n", flat, DM_MAX_DEPTH);
				} else {
					walk_avps(a, fname, ev, depth + 1);
				}
			} else if (ah->avp_value) {
				char vbuf[1024];
				char *vptr = vbuf;
				switch (ad.avp_basetype) {
				case AVP_TYPE_OCTETSTRING: {
					/* ponytail: embedded NULs truncate; fine for signalling payloads.
					 * Values > 1 KB heap-allocate (Sh User-Data XML runs to several KB);
					 * 64 KB cap. */
					size_t n = ah->avp_value->os.len;
					if (n > 65535) {
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
											  "diameter: AVP %s truncated from %zu to 65535 bytes\n", flat, n);
							n = 65535;
						}
					if (n > sizeof(vbuf) - 1) {
						vptr = malloc(n + 1);
						if (!vptr) {
								switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
												  "diameter: AVP %s truncated to %zu bytes (out of memory)\n", flat, sizeof(vbuf) - 1);
								vptr = vbuf; n = sizeof(vbuf) - 1;
							}
					}
					memcpy(vptr, ah->avp_value->os.data, n);
					vptr[n] = '\0';
					break;
				}
				case AVP_TYPE_INTEGER32:  snprintf(vbuf, sizeof(vbuf), "%d", ah->avp_value->i32); break;
				case AVP_TYPE_INTEGER64:  snprintf(vbuf, sizeof(vbuf), "%" PRId64, (int64_t)ah->avp_value->i64); break;
				case AVP_TYPE_UNSIGNED32: snprintf(vbuf, sizeof(vbuf), "%u", ah->avp_value->u32); break;
				case AVP_TYPE_UNSIGNED64: snprintf(vbuf, sizeof(vbuf), "%" PRIu64, (uint64_t)ah->avp_value->u64); break;
				case AVP_TYPE_FLOAT32:    snprintf(vbuf, sizeof(vbuf), "%.9g", (double)ah->avp_value->f32); break;
				case AVP_TYPE_FLOAT64:    snprintf(vbuf, sizeof(vbuf), "%.17g", ah->avp_value->f64); break;
				default: vbuf[0] = '\0'; break;
				}
				add_avp_header(ev, flat, vptr, NULL, 0);
				if (vptr != vbuf) free(vptr);
			}
		} else {
			/* not in any dictionary: name it by code, value unavailable */
			if (prefix) snprintf(flat, sizeof(flat), "%s_Unknown-%u-%u", prefix, ah->avp_vendor, ah->avp_code);
			else snprintf(flat, sizeof(flat), "Unknown-%u-%u", ah->avp_vendor, ah->avp_code);
			add_avp_header(ev, flat, "<undecoded>", NULL, 0);
		}
		fd_msg_browse(a, MSG_BRW_NEXT, &a, NULL);
	}
}

switch_status_t dm_codec_decode(struct msg *m, switch_event_t *ev)
{
	/* best effort: resolves models for all dictionary-known AVPs */
	fd_msg_parse_dict(m, fd_g_config->cnf_dict, NULL);
	walk_avps(m, NULL, ev, 0);
	return SWITCH_STATUS_SUCCESS;
}
