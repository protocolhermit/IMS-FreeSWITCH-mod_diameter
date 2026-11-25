#ifndef DM_CONFIG_H
#define DM_CONFIG_H

#include <switch.h>
#include <freeDiameter/freeDiameter-host.h>
#include <freeDiameter/libfdcore.h>

typedef enum { DM_SRC_NONE = 0, DM_SRC_VAR, DM_SRC_CONST } dm_avp_source_t;

typedef struct dm_avp_tmpl {
	char *name;
	struct dict_object *dict_avp;
	enum dict_avp_basetype basetype;
	dm_avp_source_t source;
	char *value;                    /* channel-variable name or const literal */
	int mandatory;
	struct dm_avp_tmpl *children;   /* non-NULL => grouped */
	struct dm_avp_tmpl *next;
} dm_avp_tmpl_t;

typedef struct dm_command {
	char *name;
	uint32_t code;
	struct dict_object *dict_cmd_req;
	char *answer_result;            /* result name for inbound requests; NULL = DIAMETER_SUCCESS */
	dm_avp_tmpl_t *avps;
	struct dm_command *next;
} dm_command_t;

typedef struct dm_application {
	char *name;
	uint32_t id;
	uint32_t vendor_id;             /* 0 = none */
	int acct;                       /* 1 = carry Acct-Application-Id (Rf/base accounting) */
	char *dest_realm;
	struct dict_object *dict_app;
	struct disp_hdl *disp_hdl;      /* set by server mode (Task 9), else NULL */
	dm_command_t *commands;
	struct dm_application *next;
} dm_application_t;

typedef struct dm_dict_cache {
	struct dict_object *session_id;
	struct dict_object *dest_realm;
	struct dict_object *auth_app_id;
	struct dict_object *acct_app_id;
	struct dict_object *vendor_specific_app_id;
	struct dict_object *vendor_id;
} dm_dict_cache_t;

typedef struct dm_config {
	char *freediameter_conf;
	uint32_t default_timeout_ms;    /* default 5000 */
	dm_application_t *apps;
	dm_dict_cache_t cache;
} dm_config_t;

dm_config_t *dm_config_load(void);   /* NULL + ERROR log on failure */
void dm_config_free(dm_config_t *cfg);
dm_application_t *dm_config_find_app(dm_config_t *cfg, const char *name);
dm_command_t *dm_config_find_cmd(dm_application_t *app, const char *name);

#endif /* DM_CONFIG_H */
