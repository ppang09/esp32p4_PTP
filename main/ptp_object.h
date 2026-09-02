#pragma once

#include "ptp_internal.h"

extern bool s_tether_pipeline_ready;

void ptp_refresh_active_poll_window(ptp_dev_t *dev);
bool ptp_active_poll_window(const ptp_dev_t *dev, TickType_t now);
void ptp_event_health_failed(ptp_dev_t *dev, const char *reason);
void ptp_event_health_succeeded(ptp_dev_t *dev);
void ptp_completed_handle_record(ptp_dev_t *dev, uint32_t handle);
bool ptp_completed_handle_take(ptp_dev_t *dev, uint32_t handle);
bool ptp_completed_handle_known(const ptp_dev_t *dev, uint32_t handle);

esp_err_t ptp_handle_object_added(ptp_dev_t *dev, uint32_t object_handle);
esp_err_t ptp_scan_camera_objects(ptp_dev_t *dev, bool save_new_objects);
