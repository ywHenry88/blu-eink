#pragma once
#include "calendar_screen.h"
#include "cJSON.h"

bool calendar_active(void);
void calendar_stop(void);
void calendar_invalidate(void);
void calendar_accept(const cJSON *options);
bool calendar_offline(bool connected);
bool calendar_offline_timer(bool connected);
