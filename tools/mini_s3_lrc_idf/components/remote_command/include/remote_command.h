#pragma once

#include "esp_err.h"
#include "remote_types.h"

esp_err_t remote_command_init(void);
esp_err_t remote_command_submit(remote_command_type_t command);
remote_mode_t remote_command_get_mode(void);
esp_err_t remote_command_switch_mode(void);
const char *remote_command_name(remote_command_type_t command);
const char *remote_mode_name(remote_mode_t mode);
