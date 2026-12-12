#pragma once
#include "todo_screen.h"
#include "esp_err.h"
#include "cJSON.h"

bool todo_active(void);
bool todo_visible(void);
void todo_hide(void);
void todo_stop(void);
bool todo_restore(void);
task_action_t todo_edit(void);
esp_err_t todo_upload(const char *base_url);
bool todo_install(const cJSON *manifest, const uint8_t *image);
