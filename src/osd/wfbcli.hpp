#ifndef WFBCLIPP_H
#define WFBCLIPP_H

#include <atomic>

typedef struct {
	int port;
	// The thread exits once this is set. Must outlive the thread.
	const std::atomic<bool> *stop_requested;
} wfb_thread_params;

void *__WFB_CLI_THREAD__(void *param);

void clear_osd_wfbcli();
#endif
