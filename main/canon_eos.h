#pragma once

#include "ptp_internal.h"

void ptp_process_remote_command(ptp_dev_t *dev);
bool ptp_wait_or_remote_wakeup(uint32_t timeout_ms);
esp_err_t ptp_canon_eos_poll_once(ptp_dev_t *dev, bool save_new_objects);
esp_err_t ptp_canon_eos_enable_passive_tether(ptp_dev_t *dev);
