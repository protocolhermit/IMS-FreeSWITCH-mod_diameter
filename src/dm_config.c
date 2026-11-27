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

#include "dm_config.h"
#include "dm_num.h"

static int cfg_u32(const char *s, uint32_t *out)
{
	uint64_t v;
	if (zstr(s) || dm_parse_u64(s, &v, UINT32_MAX)) return -1;
	*out = (uint32_t)v;
	return 0;
}

static int str_to_basetype(const char *s, enum dict_avp_basetype *out)
{
	if (!strcasecmp(s, "octetstring")) *out = AVP_TYPE_OCTETSTRING;
	else if (!strcasecmp(s, "integer32")) *out = AVP_TYPE_INTEGER32;
	else if (!strcasecmp(s, "integer64")) *out = AVP_TYPE_INTEGER64;
	else if (!strcasecmp(s, "unsigned32")) *out = AVP_TYPE_UNSIGNED32;
	else if (!strcasecmp(s, "unsigned64")) *out = AVP_TYPE_UNSIGNED64;
	else if (!strcasecmp(s, "float32")) *out = AVP_TYPE_FLOAT32;
	else if (!strcasecmp(s, "float64")) *out = AVP_TYPE_FLOAT64;
	else if (!strcasecmp(s, "grouped")) *out = AVP_TYPE_GROUPED;
	else return -1;
	return 0;
}

static struct dict_object *ensure_vendor(uint32_t vendor_id)
{
	struct dict_object *v = NULL;
	struct dict_vendor_data vd;
	char vname[32];

	if (!vendor_id) return NULL;
	if (fd_dict_search(fd_g_config->cnf_dict, DICT_VENDOR, VENDOR_BY_ID, &vendor_id, &v, ENOENT) == 0) {
		return v;
	}
	snprintf(vname, sizeof(vname), "Vendor-%u", vendor_id);
	vd.vendor_id = vendor_id;
	vd.vendor_name = vname;
	if (fd_dict_new(fd_g_config->cnf_dict, DICT_VENDOR, &vd, NULL, &v) != 0) {
		return NULL;
	}
	return v;
}

static void process_defines(switch_xml_t dict_xml)
{
	switch_xml_t d;

	if (!dict_xml) return;
	for (d = switch_xml_child(dict_xml, "define"); d; d = d->next) {
		const char *name = switch_xml_attr_soft(d, "name");
		const char *code = switch_xml_attr_soft(d, "code");
		const char *vendor = switch_xml_attr(d, "vendor-id");
		const char *btype = switch_xml_attr_soft(d, "base-type");
		struct dict_object *obj = NULL;
		struct dict_avp_data ad;

		if (zstr(name) || zstr(code) || zstr(btype)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "diameter: <define> needs name/code/base-type, skipping '%s'\n", name);
			continue;
		}
		if (fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
						   (void *)name, &obj, ENOENT) == 0) {
			continue;	/* dictionary already knows it; dictionary wins */
		}
		memset(&ad, 0, sizeof(ad));
		if (cfg_u32(code, &ad.avp_code) || (vendor && cfg_u32(vendor, &ad.avp_vendor))) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "diameter: define '%s': code/vendor-id must be unsigned 32-bit integers, skipping\n", name);
			continue;
		}
		ad.avp_name = (char *)name;
		{
			/* m-bit: must (default; M set) | may (not checked on receive, clear when sent) | must-not */
			const char *mb = switch_xml_attr_soft(d, "m-bit");
			int must = zstr(mb) || !strcasecmp(mb, "must");
			int may = !zstr(mb) && !strcasecmp(mb, "may");
			if (!must && !may && strcasecmp(mb, "must-not")) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "diameter: define '%s': bad m-bit '%s' (must|may|must-not), skipping\n", name, mb);
				continue;
			}
			ad.avp_flag_mask = AVP_FLAG_VENDOR | (may ? 0 : AVP_FLAG_MANDATORY);
			ad.avp_flag_val = (ad.avp_vendor ? AVP_FLAG_VENDOR : 0) | (must ? AVP_FLAG_MANDATORY : 0);
		}
		if (str_to_basetype(btype, &ad.avp_basetype) != 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "diameter: bad base-type '%s' for define '%s', skipping\n", btype, name);
			continue;
		}
		if (ad.avp_vendor && !ensure_vendor(ad.avp_vendor)) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "diameter: cannot create vendor %u for define '%s'\n", ad.avp_vendor, name);
			continue;
		}
		if (fd_dict_new(fd_g_config->cnf_dict, DICT_AVP, &ad, NULL, NULL) != 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "diameter: define '%s' rejected by dictionary (code clash?), skipping\n", name);
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
							  "diameter: defined AVP %s (code %u, vendor %u)\n", name, ad.avp_code, ad.avp_vendor);
		}
	}
}

static void free_avp_list(dm_avp_tmpl_t *t)
{
	while (t) {
		dm_avp_tmpl_t *next = t->next;
		free_avp_list(t->children);
		switch_safe_free(t->name);
		switch_safe_free(t->value);
		free(t);
		t = next;
	}
}

dm_avp_tmpl_t *dm_avp_list_clone(const dm_avp_tmpl_t *t)
{
	dm_avp_tmpl_t *head = NULL, **tail = &head;

	for (; t; t = t->next) {
		dm_avp_tmpl_t *c = calloc(1, sizeof(*c));
		switch_assert(c);
		*c = *t;
		c->name = t->name ? strdup(t->name) : NULL;
		c->value = t->value ? strdup(t->value) : NULL;
		c->children = dm_avp_list_clone(t->children);
		c->next = NULL;
		*tail = c;
		tail = &c->next;
	}
	return head;
}

/* answers are built without a channel: every leaf must be a literal */
static int all_const(const dm_avp_tmpl_t *t)
{
	for (; t; t = t->next) {
		if (t->children ? !all_const(t->children) : t->source != DM_SRC_CONST) return 0;
	}
	return 1;
}

/* DM_DT_TIME / DM_DT_ADDRESS when the AVP's derived dictionary type is Time / Address */
int dm_avp_dtype(struct dict_object *avp)
{
	struct dict_object *type = NULL;
	struct dict_type_data td;

	if (fd_dict_search(fd_g_config->cnf_dict, DICT_TYPE, TYPE_OF_AVP, avp, &type, 0) != 0 || !type) return DM_DT_NONE;
	if (fd_dict_getval(type, &td) != 0 || !td.type_name) return DM_DT_NONE;
	if (!strcmp(td.type_name, "Time")) return DM_DT_TIME;
	if (!strcmp(td.type_name, "Address")) return DM_DT_ADDRESS;
	return DM_DT_NONE;
}

/* returns NULL and sets *err on any invalid/unresolvable AVP */
static dm_avp_tmpl_t *parse_avp_list(switch_xml_t parent, int *err)
{
	dm_avp_tmpl_t *head = NULL, **tail = &head;
	switch_xml_t x;

	for (x = switch_xml_child(parent, "avp"); x; x = x->next) {
		const char *name = switch_xml_attr_soft(x, "name");
		const char *source = switch_xml_attr(x, "source");
		const char *value = switch_xml_attr(x, "value");
		struct dict_avp_data ad;
		dm_avp_tmpl_t *t = calloc(1, sizeof(*t));

		switch_assert(t);
		*tail = t;
		tail = &t->next;
		t->name = strdup(name);
		t->mandatory = switch_true(switch_xml_attr_soft(x, "mandatory"));
		t->repeat = switch_true(switch_xml_attr_soft(x, "repeat"));

		if (fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME_ALL_VENDORS,
						   (void *)name, &t->dict_avp, ENOENT) != 0 || !t->dict_avp) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "diameter: AVP '%s' not found in dictionary (add a <define> or load an extension)\n", name);
			*err = 1;
			return head;
		}
		fd_dict_getval(t->dict_avp, &ad);
		t->basetype = ad.avp_basetype;
		t->dtype = dm_avp_dtype(t->dict_avp);

		if (source && !strcasecmp(source, "var")) t->source = DM_SRC_VAR;
		else if (source && !strcasecmp(source, "const")) t->source = DM_SRC_CONST;
		else if (source && !strcasecmp(source, "counter")) t->source = DM_SRC_COUNTER;
		else t->source = DM_SRC_NONE;
		if (value) t->value = strdup(value);

		if (switch_xml_child(x, "avp")) {
			if (t->basetype != AVP_TYPE_GROUPED) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "diameter: AVP '%s' has children but is not Grouped\n", name);
				*err = 1;
				return head;
			}
			t->children = parse_avp_list(x, err);
			if (*err) return head;
		} else if (t->repeat && t->source != DM_SRC_VAR) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "diameter: AVP '%s': repeat needs source=\"var\" or child <avp> elements\n", name);
			*err = 1;
			return head;
		} else if (t->basetype == AVP_TYPE_GROUPED) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "diameter: Grouped AVP '%s' needs child <avp> elements\n", name);
			*err = 1;
			return head;
		} else if (t->source == DM_SRC_NONE) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "diameter: leaf AVP '%s' needs source=\"var|const\"\n", name);
			*err = 1;
			return head;
		} else if (!t->value) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "diameter: AVP '%s' needs a value attribute\n", name);
			*err = 1;
			return head;
		}
	}
	return head;
}

static int bootstrap_command(dm_application_t *app, dm_command_t *cmd)
{
	struct dict_cmd_data cd;
	char cname[192];

	if (fd_dict_search(fd_g_config->cnf_dict, DICT_COMMAND, CMD_BY_CODE_R,
					   &cmd->code, &cmd->dict_cmd_req, ENOENT) == 0) {
		/* request exists (e.g. CCR from dict_dcca); assume the answer does too */
		return 0;
	}
	memset(&cd, 0, sizeof(cd));
	snprintf(cname, sizeof(cname), "%s-%s-Request", app->name, cmd->name);
	cd.cmd_code = cmd->code;
	cd.cmd_name = cname;
	cd.cmd_flag_mask = CMD_FLAG_REQUEST | CMD_FLAG_PROXIABLE;
	cd.cmd_flag_val = CMD_FLAG_REQUEST | CMD_FLAG_PROXIABLE;
	if (fd_dict_new(fd_g_config->cnf_dict, DICT_COMMAND, &cd, app->dict_app, &cmd->dict_cmd_req) != 0) {
		return -1;
	}
	snprintf(cname, sizeof(cname), "%s-%s-Answer", app->name, cmd->name);
	cd.cmd_flag_val = CMD_FLAG_PROXIABLE;
	if (fd_dict_new(fd_g_config->cnf_dict, DICT_COMMAND, &cd, app->dict_app, NULL) != 0) {
		return -1;
	}
	return 0;
}

static int resolve_cache(dm_dict_cache_t *c)
{
	if (fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME, "Session-Id", &c->session_id, ENOENT) ||
		fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME, "Destination-Realm", &c->dest_realm, ENOENT) ||
		fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME, "Auth-Application-Id", &c->auth_app_id, ENOENT) ||
		fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME, "Acct-Application-Id", &c->acct_app_id, ENOENT) ||
		fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME, "Vendor-Specific-Application-Id", &c->vendor_specific_app_id, ENOENT) ||
		fd_dict_search(fd_g_config->cnf_dict, DICT_AVP, AVP_BY_NAME, "Vendor-Id", &c->vendor_id, ENOENT)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "diameter: base dictionary incomplete?!\n");
		return -1;
	}
	return 0;
}

dm_config_t *dm_config_load(void)
{
	switch_xml_t cfg, xml, x, settings, param;
	dm_config_t *c;
	int napps = 0;

	if (!(xml = switch_xml_open_cfg("diameter.conf", &cfg, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "diameter: cannot open diameter.conf\n");
		return NULL;
	}
	c = calloc(1, sizeof(*c));
	switch_assert(c);
	c->default_timeout_ms = 5000;
	c->sanitize_crlf = 1;

	if ((settings = switch_xml_child(cfg, "settings"))) {
		for (param = switch_xml_child(settings, "param"); param; param = param->next) {
			const char *name = switch_xml_attr_soft(param, "name");
			const char *val = switch_xml_attr_soft(param, "value");
			if (!strcasecmp(name, "sanitize-crlf")) c->sanitize_crlf = switch_true(val);
			else if (!strcasecmp(name, "log-avp-values")) c->log_avp_values = switch_true(val);
			else if (!strcasecmp(name, "fail-fast")) c->fail_fast = switch_true(val);
			else if (!strcasecmp(name, "default-timeout-ms")) {
					if (cfg_u32(val, &c->default_timeout_ms) || !c->default_timeout_ms) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
										  "diameter: default-timeout-ms '%s' must be a positive integer\n", val);
						goto fail;
					}
				}
		}
	}

	process_defines(switch_xml_child(cfg, "dictionary"));
	if (resolve_cache(&c->cache) != 0) goto fail;

	if ((x = switch_xml_child(cfg, "applications"))) {
		switch_xml_t ax;
		for (ax = switch_xml_child(x, "application"); ax; ax = ax->next) {
			const char *id = switch_xml_attr_soft(ax, "id");
			const char *name = switch_xml_attr_soft(ax, "name");
			const char *vendor = switch_xml_attr(ax, "vendor-id");
			const char *realm = switch_xml_attr_soft(ax, "dest-realm");
			struct dict_object *vendor_obj = NULL;
			dm_application_t *app;
			switch_xml_t cx;

			if (zstr(id) || zstr(name) || zstr(realm)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "diameter: <application> needs id/name/dest-realm\n");
				goto fail;
			}
			{
				uint32_t aid, avendor = 0;
				dm_application_t *o;
				if (cfg_u32(id, &aid) || (vendor && cfg_u32(vendor, &avendor))) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "diameter: application '%s': id/vendor-id must be unsigned 32-bit integers\n", name);
					goto fail;
				}
				for (o = c->apps; o; o = o->next) {
					if (o->id == aid || !strcasecmp(o->name, name)) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
										  "diameter: duplicate application name/id '%s'/%u\n", name, aid);
						goto fail;
					}
				}
				app = calloc(1, sizeof(*app));
				switch_assert(app);
				app->next = c->apps;
				c->apps = app;
				app->name = strdup(name);
				app->id = aid;
				app->vendor_id = avendor;
			}
			app->dest_realm = strdup(realm);
			app->keep_session = switch_true(switch_xml_attr_soft(ax, "keep-session"));
			{
				/* Base accounting (Rf, app 3) uses Acct-Application-Id; default on for id 3 */
				const char *acct = switch_xml_attr(ax, "acct");
				app->acct = acct ? switch_true(acct) : (app->id == 3);
			}

			vendor_obj = ensure_vendor(app->vendor_id);
			if (fd_dict_search(fd_g_config->cnf_dict, DICT_APPLICATION, APPLICATION_BY_ID,
							   &app->id, &app->dict_app, ENOENT) != 0) {
				struct dict_application_data adata = { app->id, app->name };
				if (fd_dict_new(fd_g_config->cnf_dict, DICT_APPLICATION, &adata, vendor_obj, &app->dict_app) != 0) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "diameter: cannot create application %u\n", app->id);
					goto fail;
				}
			}
			/* advertise in CER; must happen before fd_core_start().
			 * On `diameter reload` (core already running) this harmlessly
			 * re-advertises an already-supported app — freeDiameter ignores
			 * the duplicate advertisement. */
			fd_disp_app_support(app->dict_app, vendor_obj, !app->acct, app->acct);

			for (cx = switch_xml_child(ax, "command"); cx; cx = cx->next) {
				const char *ccode = switch_xml_attr_soft(cx, "code");
				const char *cname = switch_xml_attr_soft(cx, "name");
				dm_command_t *cmd;
				int err = 0;

				if (zstr(ccode) || zstr(cname)) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "diameter: <command> needs code/name\n");
					goto fail;
				}
				{
					uint32_t code;
					dm_command_t *o;
					if (cfg_u32(ccode, &code)) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
										  "diameter: command '%s': code '%s' is not an unsigned 32-bit integer\n", cname, ccode);
						goto fail;
					}
					for (o = app->commands; o; o = o->next) {
						if (o->code == code || !strcasecmp(o->name, cname)) {
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
											  "diameter: duplicate command name/code '%s'/%u in %s\n", cname, code, app->name);
							goto fail;
						}
					}
					cmd = calloc(1, sizeof(*cmd));
					switch_assert(cmd);
					cmd->next = app->commands;
					app->commands = cmd;
					cmd->name = strdup(cname);
					cmd->code = code;
				}
				{
					const char *ar = switch_xml_attr(cx, "answer-result");
					if (!zstr(ar)) cmd->answer_result = strdup(ar);
				}
				{
					const char *at = switch_xml_attr(cx, "answer-timeout-ms");
					if (at && (cfg_u32(at, &cmd->answer_timeout_ms) || cmd->answer_timeout_ms > 10000)) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
										  "diameter: command %s: answer-timeout-ms '%s' must be 0..10000\n", cname, at);
						goto fail;
					}
				}
				{
					const char *ct = switch_xml_attr(cx, "cache-ttl-ms"), *ck = switch_xml_attr(cx, "cache-key");
					if (ct && (cfg_u32(ct, &cmd->cache_ttl_ms) || zstr(ck))) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
										  "diameter: command %s: cache-ttl-ms needs an unsigned integer and a cache-key\n", cname);
						goto fail;
					}
					if (cmd->cache_ttl_ms) cmd->cache_key = strdup(ck);
				}
				if (bootstrap_command(app, cmd) != 0) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "diameter: cannot bootstrap command %u\n", cmd->code);
					goto fail;
				}
				cmd->avps = parse_avp_list(cx, &err);
				if (err) goto fail;
				{
					switch_xml_t ans = switch_xml_child(cx, "answer");
					if (ans) {
						cmd->answer_avps = parse_avp_list(ans, &err);
						if (err || !all_const(cmd->answer_avps)) {
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
											  "diameter: command %s: <answer> AVPs must be valid and source=\"const\"\n", cname);
							goto fail;
						}
					}
				}
			}
			napps++;
		}
	}

	switch_xml_free(xml);
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "diameter: loaded %d application(s)\n", napps);
	return c;

fail:
	switch_xml_free(xml);
	dm_config_free(c);
	return NULL;
}

void dm_avp_list_free(dm_avp_tmpl_t *list) { free_avp_list(list); }

void dm_config_free(dm_config_t *c)
{
	dm_application_t *a;

	if (!c) return;
	a = c->apps;
	while (a) {
		dm_application_t *anext = a->next;
		dm_command_t *m = a->commands;
		while (m) {
			dm_command_t *mnext = m->next;
			free_avp_list(m->avps);
			free_avp_list(m->answer_avps);
			switch_safe_free(m->name);
			switch_safe_free(m->answer_result);
			switch_safe_free(m->cache_key);
			free(m);
			m = mnext;
		}
		switch_safe_free(a->name);
		switch_safe_free(a->dest_realm);
		free(a);
		a = anext;
	}
	free(c);
}

dm_application_t *dm_config_find_app(dm_config_t *c, const char *name)
{
	dm_application_t *a;
	for (a = c ? c->apps : NULL; a; a = a->next) {
		if (!strcasecmp(a->name, name)) return a;
	}
	return NULL;
}

dm_command_t *dm_config_find_cmd(dm_application_t *app, const char *name)
{
	dm_command_t *m;
	for (m = app ? app->commands : NULL; m; m = m->next) {
		if (!strcasecmp(m->name, name)) return m;
	}
	return NULL;
}
