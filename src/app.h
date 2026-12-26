#ifndef APP_H
#define APP_H

#include "render.h"

#define SYNCOSM_VERSION "2.0.0"
#define SYNCOSM_PORT    8093
#define SYNCOSM_CREDIT  "made by @Targ1ta1"

int  app_init(int argc, char **argv);
int  app_run(void);
void app_shutdown(void);
/* after a failed init: keep answering /api/status until /api/quit */
void app_wait_quit(void);
/* async-signal-safe: SIGTERM / SIGINT / SIGHUP ask the main loop to quit */
void app_request_quit(void);



#endif
