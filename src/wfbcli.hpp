#ifndef WFBCLIPP_H
#define WFBCLIPP_H

#include <netinet/in.h>

extern int wfb_thread_signal;

typedef struct {
	char host[INET_ADDRSTRLEN];
	int port;
} wfb_thread_params;

void *__WFB_CLI_THREAD__(void *param);

void clear_osd_wfbcli();
#endif
