#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_POINTS 96

typedef struct {
    const char *symbol;
    const char *encoded_symbol;
    const char *timezone;
    int open_minute;
    int close_minute;
} market_t;

typedef struct {
    size_t count;
    int32_t points[MAX_POINTS];
    uint8_t slots[MAX_POINTS];
    size_t total_slots;
    int32_t prev_close;
    bool has_prev;
    char date[24];
    char window[32];
    bool today;
    bool open_now;
} series_t;

extern const market_t markets[2];
bool parse_market(const market_t *market, const char *body, series_t *out);
