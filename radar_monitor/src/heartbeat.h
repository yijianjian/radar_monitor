#ifndef HEARTBEAT_H
#define HEARTBEAT_H

#include "radar_pool.h"

/* Start the temperature heartbeat thread.
 * interval_sec: seconds between each temperature sample (default 60). */
void heartbeat_start(radar_pool_t* pool, int interval_sec);

/* Signal the heartbeat thread to stop and wait for it to finish. */
void heartbeat_stop(void);

#endif /* HEARTBEAT_H */
