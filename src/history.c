#include "history.h"
#include "pico/platform/sections.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

// The history lives in RAM that is not cleared at startup, so it survives
// watchdog resets and planned reboots (self-heal, web UI). It is protected
// by a magic number and checksum and is only lost on a real power cut.
#define HISTORY_MAGIC 0x48495354u  // "HIST"

typedef struct {
    uint32_t magic;
    uint32_t write_index;
    uint32_t event_count;
    history_event_t events[HISTORY_MAX_EVENTS];
    uint32_t checksum;
} history_store_t;

static history_store_t __uninitialized_ram(g_hist);

static uint32_t history_checksum(const history_store_t *h) {
    // Simple FNV-1a over everything before the checksum field
    const uint8_t *p = (const uint8_t *)h;
    size_t len = offsetof(history_store_t, checksum);
    uint32_t sum = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        sum = (sum ^ p[i]) * 16777619u;
    }
    return sum;
}

void history_init(void) {
    if (g_hist.magic == HISTORY_MAGIC &&
        g_hist.write_index < HISTORY_MAX_EVENTS &&
        g_hist.event_count <= HISTORY_MAX_EVENTS &&
        g_hist.checksum == history_checksum(&g_hist)) {
        printf("History: kept %lu events across reboot\n", (unsigned long)g_hist.event_count);
        return;
    }
    memset(&g_hist, 0, sizeof(g_hist));
    g_hist.magic = HISTORY_MAGIC;
    g_hist.checksum = history_checksum(&g_hist);
}

void history_log(uint8_t zone, history_trigger_t trigger, int16_t duration_sec) {
    history_event_t *e = &g_hist.events[g_hist.write_index];
    e->timestamp = (uint32_t)time(NULL);
    e->zone = zone;
    e->trigger = (uint8_t)trigger;
    e->duration_sec = duration_sec;

    g_hist.write_index = (g_hist.write_index + 1) % HISTORY_MAX_EVENTS;
    if (g_hist.event_count < HISTORY_MAX_EVENTS) {
        g_hist.event_count++;
    }
    g_hist.checksum = history_checksum(&g_hist);
}

int history_get_count(void) {
    return (int)g_hist.event_count;
}

static const char *trigger_str(uint8_t trigger) {
    switch (trigger) {
    case HIST_MANUAL:      return "manual";
    case HIST_SCHEDULE:    return "schedule";
    case HIST_PROGRAM:     return "program";
    case HIST_FREEZE_SKIP: return "freeze_skip";
    default:               return "unknown";
    }
}

int history_get_json(char *buf, size_t buflen) {
    char *p = buf;
    int remaining = (int)buflen;
    int n;

    n = snprintf(p, remaining, "[");
    p += n; remaining -= n;

    // Iterate newest-first
    for (int i = 0; i < (int)g_hist.event_count && remaining > 80; i++) {
        int idx = ((int)g_hist.write_index - 1 - i + HISTORY_MAX_EVENTS) % HISTORY_MAX_EVENTS;
        const history_event_t *e = &g_hist.events[idx];

        n = snprintf(p, remaining, "%s{\"z\":%d,\"t\":\"%s\",\"d\":%d,\"ts\":%lu}",
                     i > 0 ? "," : "",
                     e->zone, trigger_str(e->trigger),
                     e->duration_sec, (unsigned long)e->timestamp);
        if (n < 0 || n >= remaining) {
            break;
        }
        p += n; remaining -= n;
    }

    if (remaining > 1) {
        n = snprintf(p, remaining, "]");
        p += n;
    }

    return (int)(p - buf);
}
