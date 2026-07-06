#include <switch.h>

SWITCH_MODULE_LOAD_FUNCTION(mod_diameter_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_diameter_shutdown);
SWITCH_MODULE_DEFINITION(mod_diameter, mod_diameter_load, mod_diameter_shutdown, NULL);

SWITCH_MODULE_LOAD_FUNCTION(mod_diameter_load)
{
	*module_interface = switch_loadable_module_create_module_interface(pool, modname);
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "mod_diameter loaded (skeleton)\n");
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_diameter_shutdown)
{
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "mod_diameter shutdown\n");
	return SWITCH_STATUS_SUCCESS;
}
