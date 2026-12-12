/* Static service units.  Add a row here to make a service available to init
 * and the CLI/GUI.  The executable must be in the command pack (or a mounted
 * filesystem). */
#include "service_proto.h"

const struct svc_def svc_defs[] = {
	{ "websrv", "/ramfs/bin/websrv", "8080",
	  "HTTP + WebDAV server", SVC_AUTOSTART },
	{ "telnetd", "/ramfs/bin/telnetd", "23",
	  "Plain TCP command shell (no authentication)", SVC_AUTOSTART },
};

const unsigned int svc_def_count =
	sizeof(svc_defs) / sizeof(svc_defs[0]);
