#pragma once

#include "lvgl.h"
#include "market.h"

void dashboard_create(lv_obj_t *page);
void dashboard_start(void);
bool dashboard_ble_requested(void);
bool dashboard_start_local(void);
void dashboard_poll(void);
void dashboard_indoor(float temperature, float humidity);
const market_t *dashboard_market(int slot);
