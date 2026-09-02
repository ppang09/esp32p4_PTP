#pragma once

#include "ptp_internal.h"

extern SemaphoreHandle_t s_usb_host_ready_sem;
extern ptp_dev_t s_ptp_dev;

void usb_host_daemon_task(void *arg);
void usb_client_task(void *arg);
