#include <switch.h>
#include <freeDiameter/freeDiameter-host.h>
#include <freeDiameter/libfdcore.h>
#include <dlfcn.h>
#include "dm_config.h"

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

SWITCH_MODULE_LOAD_FUNCTION(mod_diameter_load)
{
	char *fdconf;

	*module_interface = switch_loadable_module_create_module_interface(pool, modname);
	memset(&globals, 0, sizeof(globals));

	if (!(fdconf = dm_fdconf_path(pool))) {
		return SWITCH_STATUS_GENERR;
	}

	/* FreeSWITCH dlopen()s mod_diameter.so (and the libfdcore/libfdproto it links)
	 * RTLD_LOCAL. freeDiameter's dictionary .fdx extensions are unlinked plugins
	 * that resolve their fd_* symbols against the process-wide global scope, so
	 * without this they fail to dlopen with EINVAL. Re-dlopen with RTLD_GLOBAL to
	 * promote the already-loaded libs into that scope before touching fd_core. */
	dlopen("libfdproto.so.6", RTLD_NOW | RTLD_GLOBAL);
	dlopen("libfdcore.so.6", RTLD_NOW | RTLD_GLOBAL);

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
	if (fd_core_start() != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "diameter: fd_core_start failed\n");
		fd_core_shutdown();
		fd_core_wait_shutdown_complete();
		return SWITCH_STATUS_GENERR;
	}
	globals.fd_started = 1;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
					  "diameter: freeDiameter core started (identity %s)\n", fd_g_config->cnf_diamid);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_diameter_shutdown)
{
	if (globals.fd_started) {
		fd_core_shutdown();
		fd_core_wait_shutdown_complete();
	}
	dm_config_free(globals.cfg);
	globals.cfg = NULL;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "diameter: shutdown complete\n");
	return SWITCH_STATUS_SUCCESS;
}
