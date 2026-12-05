#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
typedef void (*juvenal_ws_done_fn)(bool success, bool finished_by_button);
esp_err_t juvenal_ws_init(int16_t *capture_buffer, size_t capacity, juvenal_ws_done_fn done);
bool juvenal_ws_wake(void);
bool juvenal_ws_button_start(void);
void juvenal_ws_request_finish(void);
bool juvenal_ws_notify(const char *base, const char *job, const char *offer, int expression);
bool juvenal_ws_notification_played(void);
bool juvenal_ws_notification_started(void);
void juvenal_ws_on_pcm(const int16_t *samples, size_t count);
bool juvenal_ws_active(void);
bool juvenal_ws_configured(void);
bool juvenal_ws_valid_config(const char *url);
void juvenal_ws_status(char *output, size_t capacity);
