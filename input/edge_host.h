#ifndef EDGE_HOST_H
#define EDGE_HOST_H

#include <stdbool.h>

/* Run the USB service instead of SDL. Only Wine changes the visible product ID. */
int edge_host_run(const char *dir, bool as_dualsense);

#endif
