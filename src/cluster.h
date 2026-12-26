#ifndef SYNCOSM_CLUSTER_H
#define SYNCOSM_CLUSTER_H

#include "route.h"

enum { CLUSTER_OFF, CLUSTER_FORD, CLUSTER_GAL };
void cluster_start(int mode);
void cluster_set_mode(int mode);
int cluster_mode(void);
int cluster_state(void);            /* 0 idle, 1 active, 2 GAL only, 3 send failed */
void cluster_publish(const maneuver_t *mv, double distance, double remaining,
                     double seconds, const char *destination, int route_version,
                     int active, int arrived);
void cluster_stop(void);

#endif
