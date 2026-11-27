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

#include "dm_codec.h"
#include "dm_num.h"
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <ctype.h>
#include <arpa/inet.h>
#include <netinet/in.h>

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

/* Time (unix epoch seconds) and Address (IPv4/IPv6 text) are not plain octets on the
 * wire (NTP seconds / family-prefixed); let the dictionary type's encoder convert.
 * Returns 0 ok, -1 bad value. */
static int set_derived_value(struct avp *avp, int dtype, const char *v)
{
	if (dtype == DM_DT_TIME) {
		int64_t sv;
		time_t tt;
		if (dm_parse_i64(v, &sv, 0, UINT32_MAX)) return -1;
		tt = (time_t)sv;
		return fd_msg_avp_value_encode(&tt, avp) ? -1 : 0;
	} else {
		struct sockaddr_storage ss;
		struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
		struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
		memset(&ss, 0, sizeof(ss));
		if (inet_pton(AF_INET, v, &s4->sin_addr) == 1) ss.ss_family = AF_INET;
		else if (inet_pton(AF_INET6, v, &s6->sin6_addr) == 1) ss.ss_family = AF_INET6;
		else return -1;
		return fd_msg_avp_value_encode(&ss, avp) ? -1 : 0;
	}
}

/* Enumerated AVPs (CC-Request-Type, Auth-Session-State, ...): accept the dictionary name
 * ("INITIAL_REQUEST") as well as the number. 0 = found. */
static int try_enum(struct dict_object *avp, const char *name, union avp_value *out)
{
	struct dict_object *type = NULL, *ev = NULL;
	struct dict_enumval_request rq;
	struct dict_enumval_data ed;

	if (!isalpha((unsigned char)name[0])) return -1;
	if (fd_dict_search(fd_g_config->cnf_dict, DICT_TYPE, TYPE_OF_AVP, avp, &type, 0) || !type) return -1;
	memset(&rq, 0, sizeof(rq));
	rq.type_obj = type;
	rq.search.enum_name = (char *)name;
	if (fd_dict_search(fd_g_config->cnf_dict, DICT_ENUMVAL, ENUMVAL_BY_STRUCT, &rq, &ev, ENOENT)) return -1;
	memset(&ed, 0, sizeof(ed));
	if (fd_dict_getval(ev, &ed)) return -1;
	*out = ed.enum_value;
	return 0;
}

#define DM_MAX_REPEAT 64  /* cap on repeat="true" iterations */

static const char *lookup_value(dm_avp_tmpl_t *t, switch_channel_t *channel, switch_event_t *overrides,
								const char *sfx)
{
	const char *v = NULL;
	char name[256];
	if (t->source == DM_SRC_CONST) return t->value;
	if (t->source != DM_SRC_VAR) return NULL;
	snprintf(name, sizeof(name), "%s%s", t->value, sfx);
	if (overrides) v = switch_event_get_header(overrides, name);
	if (!v && channel) v = switch_channel_get_variable(channel, name);
	return v;
}

static switch_status_t encode_list(dm_avp_tmpl_t *list, msg_or_avp *parent,
								   switch_channel_t *channel, switch_event_t *overrides,
								   const char *sfx, int enforce, int *added, int *varhits, char **err);

/* Encodes one occurrence of t under parent. *emitted=1 if an AVP was added.
 * require_hit (repeat iterations > 1): only emit if a variable actually supplied a value. */
static switch_status_t encode_one(dm_avp_tmpl_t *t, msg_or_avp *parent,
								  switch_channel_t *channel, switch_event_t *overrides,
								  const char *sfx, int enforce, int require_hit,
								  int *emitted, int *varhits, char **err)
{
	struct avp *avp = NULL;

	*emitted = 0;
	if (t->children) {
		int child_added = 0, hits = 0;
		if (fd_msg_avp_new(t->dict_avp, 0, &avp) != 0) goto fderr;
		if (encode_list(t->children, avp, channel, overrides, sfx, enforce, &child_added, &hits, err) != SWITCH_STATUS_SUCCESS) {
			fd_msg_free(avp);
			return SWITCH_STATUS_FALSE;
		}
		if (!child_added || (require_hit && !hits)) {
			fd_msg_free(avp);
			if (!child_added && t->mandatory && enforce) {
				*err = strdup(t->name);
				return SWITCH_STATUS_FALSE;
			}
			return SWITCH_STATUS_SUCCESS;
		}
		if (fd_msg_avp_add(parent, MSG_BRW_LAST_CHILD, avp) != 0) {
			fd_msg_free(avp);
			goto fderr;
		}
		*varhits += hits;
		*emitted = 1;
		return SWITCH_STATUS_SUCCESS;
	} else {
		const char *v = lookup_value(t, channel, overrides, sfx);
		char cbuf[24];
		union avp_value val;
		char *end = NULL;
		int64_t sv = 0;
		uint64_t uv = 0;
		int bad = 0;

		if (t->source == DM_SRC_COUNTER && channel) {   /* CC-Request-Number etc.: 0 first, then +1 per request */
			const char *last = switch_channel_get_variable(channel, t->value);
			snprintf(cbuf, sizeof(cbuf), "%u", zstr(last) ? 0 : (unsigned)strtoul(last, NULL, 10) + 1);
			v = cbuf;
		}
		if (zstr(v)) {          /* unset or empty: counts as missing */
			if (t->mandatory && enforce) {
				*err = strdup(t->name);
				return SWITCH_STATUS_FALSE;
			}
			return SWITCH_STATUS_SUCCESS;
		}
		if (t->basetype == AVP_TYPE_OCTETSTRING && t->dtype) {
			if (fd_msg_avp_new(t->dict_avp, 0, &avp) != 0) goto fderr;
			if (set_derived_value(avp, t->dtype, v) != 0) {
				fd_msg_free(avp);
				*err = strdup(t->name);
				return SWITCH_STATUS_FALSE;
			}
			if (fd_msg_avp_add(parent, MSG_BRW_LAST_CHILD, avp) != 0) {
				fd_msg_free(avp);
				goto fderr;
			}
			if (t->source == DM_SRC_VAR) (*varhits)++;
			*emitted = 1;
			return SWITCH_STATUS_SUCCESS;
		}
		memset(&val, 0, sizeof(val));
		errno = 0;
		/* numeric types: reject empty/junk/out-of-range/negative-unsigned instead of
		 * silently sending a wrapped value (see dm_num.h) */
		switch (t->basetype) {
		case AVP_TYPE_OCTETSTRING: val.os.data = (uint8_t *)v; val.os.len = strlen(v); break;
		case AVP_TYPE_INTEGER32:   if (!try_enum(t->dict_avp, v, &val)) break; bad = dm_parse_i64(v, &sv, INT32_MIN, INT32_MAX); val.i32 = (int32_t)sv; break;
		case AVP_TYPE_INTEGER64:   bad = dm_parse_i64(v, &sv, INT64_MIN, INT64_MAX); val.i64 = sv; break;
		case AVP_TYPE_UNSIGNED32:  if (!try_enum(t->dict_avp, v, &val)) break; bad = dm_parse_u64(v, &uv, UINT32_MAX); val.u32 = (uint32_t)uv; break;
		case AVP_TYPE_UNSIGNED64:  bad = dm_parse_u64(v, &uv, UINT64_MAX); val.u64 = uv; break;
		case AVP_TYPE_FLOAT32:     val.f32 = strtof(v, &end); break;
		case AVP_TYPE_FLOAT64:     val.f64 = strtod(v, &end); break;
		default: return SWITCH_STATUS_SUCCESS;
		}
		if (bad || (end && (end == v || *end != '\0' || errno == ERANGE))) {
			*err = strdup(t->name);
			return SWITCH_STATUS_FALSE;
		}
		if (fd_msg_avp_new(t->dict_avp, 0, &avp) != 0) goto fderr;
		if (fd_msg_avp_setvalue(avp, &val) != 0 ||
			fd_msg_avp_add(parent, MSG_BRW_LAST_CHILD, avp) != 0) {
			fd_msg_free(avp);
			goto fderr;
		}
		if (t->source == DM_SRC_COUNTER) switch_channel_set_variable(channel, t->value, cbuf);
		if (t->source == DM_SRC_VAR) (*varhits)++;
		*emitted = 1;
		return SWITCH_STATUS_SUCCESS;
	}

fderr:
	*err = strdup(DM_ERR_INTERNAL);
	return SWITCH_STATUS_FALSE;
}

/* sfx: variable-name suffix of the enclosing repeat iteration ("" , "_2", ...).
 * enforce: mandatory="true" is checked (off for repeat iterations > 1).
 * varhits: number of variable-sourced leaves that supplied a value. */
static switch_status_t encode_list(dm_avp_tmpl_t *list, msg_or_avp *parent,
								   switch_channel_t *channel, switch_event_t *overrides,
								   const char *sfx, int enforce, int *added, int *varhits, char **err)
{
	dm_avp_tmpl_t *t;

	for (t = list; t; t = t->next) {
		int emitted = 0, i;
		char isfx[64];

		if (encode_one(t, parent, channel, overrides, sfx, enforce, 0, &emitted, varhits, err) != SWITCH_STATUS_SUCCESS)
			return SWITCH_STATUS_FALSE;
		if (emitted) (*added)++;
		if (!t->repeat || !emitted) continue;
		/* repeat: <var>, <var>_2, <var>_3 ... (same naming as decoded repeats) until a gap */
		for (i = 2; i <= DM_MAX_REPEAT; i++) {
			snprintf(isfx, sizeof(isfx), "%s_%d", sfx, i);
			if (encode_one(t, parent, channel, overrides, isfx, 0, 1, &emitted, varhits, err) != SWITCH_STATUS_SUCCESS)
				return SWITCH_STATUS_FALSE;
			if (!emitted) break;
			(*added)++;
		}
	}
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t dm_codec_encode_avps(dm_avp_tmpl_t *list, msg_or_avp *parent)
{
	int added = 0, varhits = 0;
	char *err = NULL;
	switch_status_t st = encode_list(list, parent, NULL, NULL, "", 0, &added, &varhits, &err);
	free(err);
	return st;
}

switch_status_t dm_codec_encode(dm_config_t *cfg, dm_application_t *app, dm_command_t *cmd,
								switch_channel_t *channel, switch_event_t *overrides,
								struct msg **out, char **err_detail)
{
	struct msg *m = NULL;
	struct msg_hdr *hdr = NULL;
	int added = 0, varhits = 0;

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
		char kname[96];
		if (app->keep_session && channel) {   /* Ro/Rf: do_request stores the first answer's Session-Id here */
			snprintf(kname, sizeof(kname), "diameter_session_id_%s", app->name);
			sid = switch_channel_get_variable(channel, kname);
		}
		if (!sid && overrides) sid = switch_event_get_header(overrides, "diameter_session_id");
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

	if (encode_list(cmd->avps, m, channel, overrides, "", 1, &added, &varhits, err_detail) != SWITCH_STATUS_SUCCESS) {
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

#define DM_MAX_AVPS 2048  /* decoded AVPs per message: add_avp_header dedupe is quadratic in repeats */

static void walk_avps(msg_or_avp *parent, const char *prefix, switch_event_t *ev, int depth, int *budget)
{
	struct avp *a = NULL;

	fd_msg_browse(parent, MSG_BRW_FIRST_CHILD, &a, NULL);
	while (a) {
		struct avp_hdr *ah = NULL;
		if ((*budget)-- <= 0) {
			if (*budget == -1) {
				switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "DM-Decode-Truncated", "1");
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "diameter: message has more than %d AVPs, rest not decoded\n", DM_MAX_AVPS);
			}
			return;
		}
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
					walk_avps(a, fname, ev, depth + 1, budget);
				}
			} else if (ah->avp_value) {
				char vbuf[1024];
				char *vptr = vbuf;
				const uint8_t *bin = NULL;   /* set when the octets look binary: also emit -hex */
				size_t binlen = 0, trunc_from = 0;
				switch (ad.avp_basetype) {
				case AVP_TYPE_OCTETSTRING: {
					int dt = dm_avp_dtype(model);
					if (dt == DM_DT_TIME) {                  /* publish as unix epoch seconds */
						time_t tt;
						if (fd_msg_avp_value_interpret(a, &tt) == 0) {
							snprintf(vbuf, sizeof(vbuf), "%lld", (long long)tt);
							break;
						}
					} else if (dt == DM_DT_ADDRESS) {        /* publish as IPv4/IPv6 text */
						struct sockaddr_storage ss;
						if (fd_msg_avp_value_interpret(a, &ss) == 0 &&
							inet_ntop(ss.ss_family, ss.ss_family == AF_INET ?
									  (void *)&((struct sockaddr_in *)&ss)->sin_addr :
									  (void *)&((struct sockaddr_in6 *)&ss)->sin6_addr, vbuf, sizeof(vbuf))) {
							break;
						}
					}
					/* ponytail: embedded NULs truncate; fine for signalling payloads.
					 * Values > 1 KB heap-allocate (Sh User-Data XML runs to several KB);
					 * 64 KB cap. */
					size_t n = ah->avp_value->os.len, origlen = n;
					if (n > 65535) {
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
											  "diameter: AVP %s truncated from %zu to 65535 bytes\n", flat, n);
							n = 65535; trunc_from = origlen;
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
					{
						/* NUL or control bytes (other than \t \r \n) => not text: the C-string value
						 * is truncated/mangled, so also publish the full bytes as hex */
						size_t k;
						for (k = 0; k < n; k++) {
							uint8_t ch = ah->avp_value->os.data[k];
							if (ch == 0 || (ch < 0x20 && ch != '\t' && ch != '\r' && ch != '\n')) {
								bin = ah->avp_value->os.data; binlen = n;
								break;
							}
						}
					}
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
				{
					char fn[512];
					add_avp_header(ev, flat, vptr, fn, sizeof(fn));
					if (trunc_from) {   /* make cut-off XML detectable instead of silently malformed */
						char tname[540], tval[24];
						snprintf(tname, sizeof(tname), "AVP-%s-truncated", fn);
						snprintf(tval, sizeof(tval), "%zu", trunc_from);
						switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, tname, tval);
					}
					if (bin) {
						char *hex = malloc(binlen * 2 + 1), hname[520];
						if (hex) {
							size_t k;
							for (k = 0; k < binlen; k++) { hex[k * 2] = "0123456789abcdef"[bin[k] >> 4]; hex[k * 2 + 1] = "0123456789abcdef"[bin[k] & 15]; }
							hex[binlen * 2] = '\0';
							snprintf(hname, sizeof(hname), "AVP-%s-hex", fn);
							switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, hname, hex);
							free(hex);
						}
					}
				}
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
	int budget = DM_MAX_AVPS;
	walk_avps(m, NULL, ev, 0, &budget);
	return SWITCH_STATUS_SUCCESS;
}
